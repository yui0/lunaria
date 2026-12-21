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
#include "lunaria_file.h"
#include <fcntl.h>
#include <pwd.h>
#include <grp.h>
#include <errno.h>
#ifdef __linux__
#include <linux/openat2.h>
#include <sys/eventfd.h>
#include <spawn.h>
#include <poll.h>
#include <sys/wait.h>
#include <signal.h>
#include <sys/syscall.h>
#endif
#include <unistd.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/file.h>
#include <sys/statvfs.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <netdb.h>
#include <arpa/inet.h>
#include <pthread.h>
#include <sys/uio.h>
#include <sys/ioctl.h>
#include <sys/xattr.h>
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
static uint32_t ios_uid = 501, ios_gid = 501;
static char ios_proc_comm[16];
static struct timespec ios_proc_start;
static const char *ios_main_member;
static const uint8_t *ios_entitlements;
struct ios_sigaction64 {
    uint64_t handler, trampoline;
    uint32_t mask, flags;
};
static struct ios_sigaction64 ios_sigactions[32];
static uint32_t ios_sigactions_set;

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
#include "ios_host.h"
static plist_t ios_main_manifest, ios_shared_preference_writes;
#include <dirent.h>
#include <openssl/evp.h>
#include "lunaria_os.h"
#include "ios_metal.h"
extern int64_t ios_metal_call(uint64_t op, uint64_t args);

/* Handlers written against ARMv7 registers, offered to the host-function table (which passes ios_reg). */
#define IOS_NARROW(name) static void name##_wide(ios_reg *r) \
{ \
    uint32_t narrow[16]; \
    for (unsigned i = 0; i < 16; i++) narrow[i] = (uint32_t)r[i]; \
    name(narrow); \
    for (unsigned i = 0; i < 16; i++) r[i] = narrow[i]; \
}
#include "ios_objc.h"
extern void ios_uikit_init(void);
static void ios_mach_imports(void);
static void ios_file_imports(void);
extern void ios_gles1_init(void);
extern void ios_audio_register(void);
extern uint32_t ios_uikit_orientation(void);
extern void ios_uikit_set_bundle(const char *, plist_t);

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

static uint64_t read_le64(const uint8_t *p)
{
    return read_le32(p) | ((uint64_t)read_le32(p + 4) << 32);
}

static int cache_range(size_t size, uint64_t offset, uint64_t length)
{
    return offset <= size && length <= size - offset;
}

struct ios_exports {
    const uint8_t *header;
    const char *install_name;
    const uint8_t *trie;
    size_t size;
    uint64_t base;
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

static int ios_export_address(const struct ios_exports *, const char *, uint64_t *,
                              const struct ios_exports *, size_t);

static int ios_trie_address(const struct ios_exports *module, const char *symbol,
                              uint64_t *address, const struct ios_exports *libraries,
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
                const uint8_t *cmd = module->header + (read_le32(module->header) == 0xfeedfacf ? 32 : 28);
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
                bind_leb(&p, limit, 0, &value)) return 0;
            *address = value + ((flags & 2) ? 0 : module->base);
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
                              uint64_t *address, const struct ios_exports *libraries,
                              size_t remaining_images)
{
    if (!module || !remaining_images) return 0;
    if (ios_trie_address(module, symbol, address, libraries, remaining_images)) return 1;
    const uint8_t *cmd = module->header + (read_le32(module->header) == 0xfeedfacf ? 32 : 28);
    for (uint32_t i = 0; i < read_le32(module->header + 16); i++, cmd += read_le32(cmd + 4)) {
        if (read_le32(cmd) != 0x8000001f) continue;
        const char *name = (const char *)cmd + read_le32(cmd + 8);
        if (ios_export_address(ios_dependency(libraries, name), symbol, address,
                               libraries, remaining_images - 1)) return 1;
    }
    return 0;
}

extern void *arm_exec_a64_image_pointer(uint64_t, size_t, unsigned);
extern void arm_exec_write32(uint32_t, uint32_t);

/* Weak definitions coalesce: every use binds to the first image, in load order, that defines the symbol. */
static const struct ios_exports *ios_weak_main;

static int ios_weak_bind64(const uint8_t *info, const uint8_t *image, const uint8_t **segments,
                           unsigned segment_count, uint64_t slide, const struct ios_exports *libraries)
{
    const uint8_t *p = image+read_le32(info+24), *end = p+read_le32(info+28);
    const char *symbol = NULL;
    unsigned flags = 0;
    const uint8_t *segment = NULL;
    uint64_t off = 0, addend = 0;
    while (p < end) {
        unsigned byte = *p++, imm = byte & 15;
        uint64_t val = 0, repeats = 1, skip = 0;
        switch (byte >> 4) {
        case 0: symbol = NULL; segment = NULL; off = addend = flags = 0; continue;
        case 1: case 3: continue;
        case 2: if (bind_leb(&p, end, 0, &val)) return -1; continue;
        case 4: {
            const uint8_t *nul = memchr(p, 0, end-p);
            if (!nul) return -1;
            symbol = (const char *)p; flags = imm; p = nul+1; continue;
        }
        case 5: continue;
        case 6: if (bind_leb(&p, end, 1, &val)) return -1; addend = val; continue;
        case 7:
            if (imm >= segment_count || bind_leb(&p, end, 0, &val)) return -1;
            segment = segments[imm]; off = val; continue;
        case 8: if (bind_leb(&p, end, 0, &val)) return -1; off += val; continue;
        case 9: break;
        case 10: if (bind_leb(&p, end, 0, &val)) return -1; skip = val; break;
        case 11: skip = imm*8; break;
        case 12:
            if (bind_leb(&p, end, 0, &repeats) || bind_leb(&p, end, 0, &val)) return -1;
            skip = val; break;
        default: return -1;
        }
        if (!segment || !symbol) return -1;
        uint64_t address = 0;
        int found = 0;
        (void)flags;
        const struct ios_exports *candidates[2] = {ios_weak_main, libraries};
        for (unsigned c = 0; c < 2 && !found; c++)
            for (const struct ios_exports *x = candidates[c]; x && !found; x = c == 0 ? NULL : x->next)
                found = ios_trie_address(x, symbol, &address, NULL, 1);
        while (found && repeats--) {
            void *target = arm_exec_a64_image_pointer(slide+read_le64(segment+24)+off, 8, 2);
            if (!target) return -1;
            uint64_t value = address+addend;
            memcpy(target, &value, 8);
            off += 8+skip;
        }
    }
    return 0;
}

/* image has already passed ios_macho_map_main's command and range checks. */
static int ios_bind_image(const uint8_t *image, const struct ios_exports *dependencies, uint64_t slide)
{
    unsigned wide = read_le32(image) == 0xfeedfacf;
    unsigned width = wide ? 8 : 4;
    static int host_ready;
    if (wide) { ios_guest64 = 1; ios_host64_init(); }
    if ((wide || !dependencies) && !host_ready) { host_ready = 1; ios_foundation_init(); ios_uikit_init(); ios_gles1_init(); if (wide) ios_gles_init(); ios_audio_register(); ios_cxx_init(); ios_mach_imports(); ios_file_imports(); }
    const uint8_t *segments[16] = {0}, *info = NULL;
    const uint8_t *cmd = image + (wide ? 32 : 28);
    uint32_t count = read_le32(image + 16), libraries = 0, segment_count = 0;
    const char **names = calloc((size_t)count + 1, sizeof *names);
    if (!names) return -1;
    int status = -1;
    for (uint32_t i = 0; i < count; i++, cmd += read_le32(cmd + 4)) {
        uint32_t type = read_le32(cmd);
        if (type == (wide ? 0x19u : 1u) && segment_count < 16) segments[segment_count++] = cmd;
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
        if (wide) {
            if (!read_le64(segments[i]+40) && read_le64(segments[i]+48))
                self.base = read_le64(segments[i]+24)+slide;
        } else if (!read_le32(segments[i]+32) && read_le32(segments[i]+36))
            self.base = read_le32(segments[i]+24);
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
        uint64_t off = 0, addend = 0;
        while (p < end) {
            unsigned byte = *p++, imm = byte & 15;
            uint64_t val = 0, repeats = 1;
            uint64_t skip = 0;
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
                addend = val; continue;
            case 7:
                if (imm >= segment_count || bind_leb(&p, end, 0, &val) || (!wide && val > UINT32_MAX))
                    goto done;
                segment = segments[imm]; off = val; continue;
            case 8:
                if (bind_leb(&p, end, 0, &val)) goto done;
                off += val; if (!wide) off = (uint32_t)off; continue;
            case 9: break;
            case 10:
                if (bind_leb(&p, end, 0, &val)) goto done;
                skip = val; break;
            case 11: skip = imm * width; break;
            case 12:
                if (bind_leb(&p, end, 0, &repeats) || bind_leb(&p, end, 0, &val))
                    goto done;
                skip = val; break;
            default: goto done;
            }
            if (!segment || !symbol || ordinal < -2 || ordinal > (int)libraries ||
                type < 1 || type > 3)
                goto done;
            uint64_t address = 0;
            uint64_t base = wide ? read_le64(segment+24)+slide : read_le32(segment+24);
            uint64_t extent = wide ? read_le64(segment+32) : read_le32(segment+28);
            unsigned bytes = type == 1 ? width : 4;
            if (repeats > extent/bytes) goto done;
            const struct ios_exports *module = ordinal == 0 ? &self : NULL;
            if (ordinal > 0) module = ios_dependency(dependencies, names[ordinal]);
            if (ordinal == -1) module = &self;
            /* Without a system cache, system imports are host-implemented. */
            int found;
            /* The host's heap serves operator new, so the host must also take operator delete. */
            static const char *const host_allocator[] = {"__ZdlPv","__ZdaPv","__ZdlPvm","__ZdaPvm",
                "__ZnwmRKSt9nothrow_t","__ZnamRKSt9nothrow_t","__ZdlPvRKSt9nothrow_t","__ZdaPvRKSt9nothrow_t"};
            int host_first = 0;
            for (unsigned h = 0; wide && h < sizeof host_allocator/sizeof *host_allocator; h++)
                if (!strcmp(symbol, host_allocator[h])) host_first = 1;
            if (wide && ios_gles_owns(symbol)) host_first = 1;      /* OpenGL ES and EGL run on the host's GL, not on ANGLE */
            if (host_first) {
                ios_va resolved = 0;
                found = ios_host_resolve(symbol,&resolved);
                address = resolved;
            } else if (!wide && ordinal > 0 && !dependencies) {
                ios_va resolved = 0;
                found = ios_host_resolve(symbol,&resolved);
                address = resolved;
            } else {
                found = ordinal == -2 ? 0 : ios_export_address(module,symbol,&address,dependencies,image_count);
                for (const struct ios_exports *lib = dependencies; ordinal == -2 && !found && lib; lib = lib->next)
                    found = ios_export_address(lib,symbol,&address,dependencies,image_count);
                /* A 64-bit app's system imports are host-implemented, as the 32-bit guest's are. */
                if (!found && wide && ordinal != 0) {
                    ios_va resolved = 0;
                    found = ios_host_resolve(symbol,&resolved);
                    address = resolved;
                }
            }
            if (!found && (flags & 1) && getenv("LUNARIA_TRACE_IOS_SLOTS")) fprintf(stderr, "[ios] weak import %s unresolved\n", symbol);
            if (!found && !(flags & 1)) {
                fprintf(stderr, "[ios] unresolved import %s from %s\n", symbol, ordinal > 0 ? names[ordinal] : "main executable");
                goto done;
            }
            while (repeats--) {
                if (!cache_range(extent,off,bytes)) goto done;
                uint64_t slot = base+off;
                uint64_t value = address+addend-(type == 3 ? slot : 0);
                if (wide) {
                    void *target = arm_exec_a64_image_pointer(slot,bytes,2);
                    if (!target) goto done;
                    memcpy(target,&value,bytes);
                } else arm_exec_write32((uint32_t)slot,(uint32_t)value);
                off += width+skip;
                if (!wide) off = (uint32_t)off;
            }
        }
    }
    if (wide) {
        /* A required dylib can have initializers even if it supplies no imports. */
        cmd = image+32;
        for (uint32_t i = 0; i < count; i++, cmd += read_le32(cmd+4)) {
            uint32_t type = read_le32(cmd);
            if (!ios_dependency_command(type) || type == 0x80000018) continue;
            const char *name = (const char *)cmd+read_le32(cmd+8);
            if (!ios_dependency(dependencies,name) && !strncmp(name,"@rpath/",7)) {
                fprintf(stderr,"[ios] unresolved library %s\n",name);
                goto done;
            }
        }
    }
    if (wide && read_le32(info+28) &&
        ios_weak_bind64(info,image,segments,segment_count,slide,dependencies)) {
        fprintf(stderr,"[ios] malformed weak binding information\n");
        goto done;
    }
    status = 0;
done:
    free(names);
    return status;
}

extern uint64_t arm_exec_a64_image_allocate(uint64_t, uint64_t, uint64_t, uint32_t, int);
extern uint64_t arm_exec_a64_image_mmap(uint64_t, uint64_t, unsigned, int, int, int, uint64_t);
extern int arm_exec_a64_image_file(uint64_t, uint64_t, unsigned, int, uint64_t);
extern int arm_exec_a64_image_segment(uint64_t, uint64_t, uint32_t, const uint8_t *, size_t);
extern void arm_exec_a64_image_unmap(uint64_t, uint64_t);

/* Original single-file dyld shared cache. Image addresses
 * and exports are interpreted at the cache's preferred (zero-slide) address. */
struct ios_cache {
    uint8_t *bytes;
    size_t size;
    uint32_t wide_mappings;
    struct ios_exports *exports;
    const struct ios_exports *head;
};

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
    uint32_t extra_count = read_le32(info + 20);
    uint64_t mask = read_le64(info + 24), add = read_le64(info + 32);
    uint64_t base = read_le64(mapping);
    unsigned width = cache->wide_mappings ? 8 : 4;
    if (!page || !mask || (mask & 3) || (width == 4 && (mask > UINT32_MAX || add > UINT32_MAX)) ||
        (uint64_t)page * count > read_le64(mapping + 8) ||
        !cache_range(len, starts, 2ull * count) ||
        !cache_range(len, extras, 2ull * extra_count)) return -1;
    unsigned shift = 0;
    while (!(mask & (UINT64_C(4) << shift))) shift++;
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
                /* A packed pointer can straddle two cache pages. The chain
                 * starts on this page, but the value spans the mapping. */
                if (at >= page || (uint64_t)i*page + at + width > read_le64(mapping+8)) return -1;
                uint64_t slot = base + (uint64_t)i*page + at;
                uint64_t raw = width == 8 ? read_le64((const uint8_t *)(uintptr_t)slot) : arm_exec_read32(slot);
                uint64_t delta = (raw & mask) >> shift, value = raw & ~mask;
                if (value) value += add;
                if (width == 8) memcpy((void *)(uintptr_t)slot, &value, 8);
                else arm_exec_write32(slot, value);
                if (!delta) break;
                if (delta > page - at) return -1;
                at += delta;
            }
        } while (more);
    }
    return 0;
}

static uint64_t ios_shared_region;

static int ios_cache_read(struct ios_cache *cache, int fd, const char *path, int wide)
{
    struct stat st;
    if (fstat(fd, &st) || st.st_size < 32 || (uintmax_t)st.st_size > SIZE_MAX) return -1;
    cache->size = (size_t)st.st_size;
    uint8_t *data = mmap(NULL, cache->size, PROT_READ, MAP_PRIVATE, fd, 0);
    if (data == MAP_FAILED) return -1;
    cache->bytes = data;
    if (memcmp(data, "dyld_v1", 7)) return -1;
    if (wide ? !memmem(data + 7, 9, "arm64", 5) :
               !memmem(data + 7, 9, "armv7", 5)) return -1;
    uint32_t maps = read_le32(data + 16), nmap = read_le32(data + 20);
    uint32_t images = read_le32(data + 24), count = read_le32(data + 28);
    if (!nmap || !count || !cache_range(cache->size, maps, (uint64_t)nmap * 32) ||
        !cache_range(cache->size, images, (uint64_t)count * 32)) return -1;
    for (uint32_t i = 0; i < nmap; i++) {
        const uint8_t *m = data + maps + (size_t)i * 32;
        uint64_t va = read_le64(m), size = read_le64(m + 8), off = read_le64(m + 16);
        if (!cache_range(cache->size, off, size)) return -1;
        if (wide) {
            if (arm_exec_a64_image_file(va, size, read_le32(m+28), fd, off)) return -1;
            cache->wide_mappings++;
        } else if (va > UINT32_MAX || size > UINT32_MAX - va || off > UINT32_MAX ||
            arm_exec_a32_image_segment((void *)path, va, size, read_le32(m + 28),
                                       data + off, size, off)) return -1;
    }
    if (maps >= 72 && read_le64(data + 64) &&
        (nmap < 2 || ios_cache_fixups(cache, data + maps + 32))) return -1;
    ios_shared_region = read_le64(data + maps);
    if (wide) return 0; /* The guest dyld interprets its own image list. */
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
    return 0;
}

static int ios_cache_open(struct ios_cache *cache, const char *path, int wide)
{
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return -1;
    int status = ios_cache_read(cache, fd, path, wide);
    close(fd);
    return status;
}

enum ios_port_kind { IOS_TASK, IOS_TASK_NAME, IOS_THREAD, IOS_HOST, IOS_REPLY, IOS_SYSTEM_CLOCK, IOS_CALENDAR_CLOCK, IOS_BOOTSTRAP, IOS_SEMAPHORE, IOS_DEFAULT_BANK_VOUCHER, IOS_DATA_VOUCHER, IOS_RECEIVE, IOS_SERVICE, IOS_PORT_SET, IOS_MEMORY_ENTRY, IOS_IO_MASTER, IOS_REGISTRY_ENTRY, IOS_DEAD_NAME, IOS_IO_ITERATOR, IOS_FRAMEBUFFER, IOS_FRAMEBUFFER_CLIENT, IOS_HID_CLIENT, IOS_RENDER_CLIENT, IOS_RENDER_FENCE, IOS_ACCELERATOR, IOS_ACCELERATOR_CLIENT, IOS_ACCELERATOR_SHARED_CLIENT, IOS_SURFACE_ROOT, IOS_SURFACE_CLIENT, IOS_KEYSTORE, IOS_KEYSTORE_CLIENT, IOS_FILEPORT, IOS_PORT_UNUSED };
struct ios_port_member {
    uint32_t name;
    struct ios_port_member *next;
};
struct ios_queued_message {
    struct ios_queued_message *next;
    uint32_t size, received_right, sender_pid, sender_uid, sender_gid;
    uint32_t local_rights;
    uint8_t bytes[];
};
struct ios_qos_override {
    struct ios_qos_override *next;
    uint64_t resource;
    uint32_t qos, explicit_refs;
};
/* Non-planar surface record copied by IOSurfaceClientCreate and Lock. */
struct ios_surface_info {
    uint64_t base, shared;
    uint32_t id, size, width, height, row, offset, format, cache, planes, reserved;
    uint16_t element_bytes;
    uint8_t element_width, element_height;
    uint32_t reserved2, seed;
};
_Static_assert(offsetof(struct ios_surface_info,seed) == 0x40,"IOSurface client layout");

struct ios_surface {
    struct ios_surface *next;
    struct ios_surface_info info;
    uint64_t mapped;
    unsigned readers, writers, use_count;
};
static uint32_t ios_last_surface_id;
struct ios_gpu_buffer {
    struct ios_gpu_buffer *next;
    struct ios_gpu_buffer *parent;
    uint64_t base, length, data, size, allocation;
    uint32_t id, references;
};

struct ios_port {
    struct ios_queued_message *first, *last;
    uint32_t queued, sequence, make_send_count, destruction_notify, send_possible_notify;
    _Bool send_possible_armed, statusbar_client, observes_notifications;
    _Bool receive_transferred;
    uint32_t xpc_service, xpc_peer;
    char *ui_app_bundle_path;
    const char *service_executable;
    struct ios_service_link *link;
    uint32_t link_name, export_token;
    _Bool remote_receiver, remote_sender, host_receiver;
    uint32_t no_senders_notify, dead_name_notify;
    uint32_t hid_event_port, hid_client_type, hid_queue_entry, hid_queue_notify;
    uint32_t render_ports[3], render_flags;
    plist_t render_options, scene_settings, scene_other_settings;
    char *render_scene;
    double render_level;
    int64_t render_alignment;
    int backing_fd_plus_one;
    _Bool file_data_volume;
    _Bool hid_queue_started;
    _Bool reapable;        /* its receiver is the absent logd: it ends with its last send right */
    plist_t hid_attributes, hid_properties, hid_matches;
    uint64_t hid_next_match;
    struct ios_port_member *members;
    uint64_t timer_deadline;
    _Bool timer_armed;
    _Bool timer, signals_disabled, cancellation_disabled, cancel_pending, canceled;
    enum ios_port_kind kind;
    uint32_t send_refs;
    uint64_t context;
    uint32_t options, queue_limit, thread_id;
    uint8_t schedule_policy, base_priority;
    char thread_name[64];
    uint8_t *voucher_data;
    uint32_t voucher_size, voucher_priority;
    _Bool voucher_bank;
    uint64_t workq_base;
    uint64_t rw_address;
    uint32_t rw_generation, rw_grant;
    _Bool rw_writer;
    uint64_t cv_address;
    uint32_t cv_sequence;
    uint64_t ulock_address, ulock_deadline, ofd_deadline;
    uint32_t recv_wait; /* port of a timed mach_msg receive */
    uint8_t ulock_opcode;
    _Bool ulock_woken, ulock_timed_out;
    _Bool worker_idle;
    struct ios_qos_override *overrides;
    uint8_t calendar_notification; /* host notification type + 1 */
    uint64_t memory_base, memory_size;
    uint32_t memory_protection;
    uint32_t registry_offset;
    enum ios_port_kind iterator_service;
    _Bool client_closed;
    struct ios_gpu_buffer *buffers;
    struct ios_surface *surfaces;
    uint32_t last_buffer_id;
    uint32_t shared_wake_port;
    uint64_t shared_callback, shared_refcon;
    uint32_t semaphore_count, semaphore_policy;
    uint32_t signal_mask, saved_signal_mask;
    _Bool signal_suspended, cancelable_wait;
    uint32_t semaphore_wait;
    uint64_t semaphore_ticket;
    _Bool semaphore_granted, semaphore_destroyed;
};
static struct ios_port *ios_ports;
static uint32_t ios_port_count, ios_port_capacity;
static uint32_t ios_debug_control_port;
static uint32_t ios_application_role;
static uint64_t ios_accelerator_trace_page;
static const uint64_t ios_a7_memory_size = UINT64_C(1) << 30;

/* Slots of ports that no longer exist, reused before the table grows. */
static uint32_t *ios_port_free_list, ios_port_free_count, ios_port_free_capacity;

#ifdef __linux__
/* Each MAKE_SEND_ONCE creates a distinct right, even when different peers
 * reply to the same receive port. Keep it until its one delivery or teardown. */
struct ios_reply_route {
    struct ios_reply_route *next;
    struct ios_service_link *link;
    uint32_t token, name;
};
static struct ios_reply_route *ios_reply_routes;
static uint32_t ios_reply_serial;

static int ios_enqueue_message64(uint32_t reply, const void *bytes, size_t length);

static void ios_discard_routes(struct ios_service_link *link, uint32_t name, int notify)
{
    struct ios_reply_route **slot = &ios_reply_routes;
    while (*slot) {
        struct ios_reply_route *r = *slot;
        if (link ? r->link == link : r->name == name) {
            *slot = r->next;
            if (notify) {
                /* The exiting task destroys every unused send-once right it held. */
                uint32_t msg[] = {18u<<8,24,0,r->name,0,71};
                ios_enqueue_message64(r->name,msg,sizeof msg);
            }
            free(r);
        } else slot = &r->next;
    }
}
#endif

static void ios_port_retire(struct ios_port *port)
{
    uint32_t index = (uint32_t)(port - ios_ports);
#ifdef __linux__
    if (port->kind == IOS_REPLY || port->kind == IOS_RECEIVE) ios_discard_routes(NULL,((index+1)<<8)|3,0);
#endif
    while (port->first) {
        struct ios_queued_message *old = port->first;
        port->first = old->next;
        free(old);
    }
    if (port->backing_fd_plus_one) close(port->backing_fd_plus_one-1);
    *port = (struct ios_port){.kind = IOS_PORT_UNUSED};
    if (ios_port_free_count == ios_port_free_capacity) {
        uint32_t capacity = ios_port_free_capacity ? ios_port_free_capacity * 2 : 256;
        uint32_t *grown = realloc(ios_port_free_list, capacity * sizeof *grown);
        if (!grown) return;
        ios_port_free_list = grown;
        ios_port_free_capacity = capacity;
    }
    ios_port_free_list[ios_port_free_count++] = index;
}

/* A port nobody can name any more: no send right is left, and nothing receives on it here. */
static void ios_port_reap(struct ios_port *port)
{
    if (port->send_refs) return;
    if (port->kind == IOS_MEMORY_ENTRY || port->kind == IOS_FILEPORT ||
        ((port->kind == IOS_RECEIVE || port->kind == IOS_REPLY) && port->reapable && port->receive_transferred))
        ios_port_retire(port);
}

static uint32_t ios_port_acquire(enum ios_port_kind kind)
{
    if (kind != IOS_FILEPORT && kind != IOS_KEYSTORE_CLIENT && kind != IOS_SURFACE_CLIENT && kind != IOS_ACCELERATOR_CLIENT && kind != IOS_ACCELERATOR_SHARED_CLIENT && kind != IOS_RENDER_FENCE && kind != IOS_RENDER_CLIENT && kind != IOS_HID_CLIENT && kind != IOS_FRAMEBUFFER_CLIENT && kind != IOS_IO_ITERATOR && kind != IOS_REGISTRY_ENTRY && kind != IOS_DATA_VOUCHER && kind != IOS_MEMORY_ENTRY && kind != IOS_PORT_SET && kind != IOS_THREAD && kind != IOS_SERVICE && kind != IOS_RECEIVE && kind != IOS_REPLY && kind != IOS_SEMAPHORE) {
        for (uint32_t i = 0; i < ios_port_count; i++) {
            if (ios_ports[i].kind != kind || !ios_ports[i].send_refs) continue;
            if (ios_ports[i].send_refs < 65535) ios_ports[i].send_refs++;
            return ((i + 1) << 8) | 3;
        }
    }
    while (ios_port_free_count) {
        uint32_t index = ios_port_free_list[--ios_port_free_count];
        if (index >= ios_port_count || ios_ports[index].kind != IOS_PORT_UNUSED) continue;
        ios_ports[index] = (struct ios_port){.kind = kind, .send_refs = kind != IOS_REPLY, .queue_limit = 5, .schedule_policy = 1, .base_priority = 31};
        return ((index + 1) << 8) | 3;
    }
    if (ios_port_count == ios_port_capacity) {
        uint32_t capacity = ios_port_capacity ? ios_port_capacity * 2 : 16;
        if (capacity > 0xffffff) return 0;
        struct ios_port *ports = realloc(ios_ports, capacity * sizeof *ports);
        if (!ports) return 0;
        ios_ports = ports;
        ios_port_capacity = capacity;
    }
    ios_ports[ios_port_count++] = (struct ios_port){.kind = kind, .send_refs = kind != IOS_REPLY, .queue_limit = 5, .schedule_policy = 1, .base_priority = 31};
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

static unsigned ios_port_type_reply(uint32_t name, uint32_t reply_port, uint32_t out[12])
{
    uint32_t index = name >> 8, type = 0;
    if ((name & 255) == 3 && index && index <= ios_port_count) {
        const struct ios_port *p = &ios_ports[index-1];
        if (p->kind == IOS_DEAD_NAME && p->send_refs) type = 1u << 20;
        else if (p->kind == IOS_PORT_SET) type = 1u << 19;
        else {
            if (p->send_refs) type |= 1u << 16;
            if (!p->receive_transferred && (p->kind == IOS_RECEIVE || p->kind == IOS_REPLY))
                type |= 1u << 17;
        }
    }
    unsigned size = type ? 40 : 36;
    uint32_t reply[] = {18u << 8, size, 0, reply_port, 0, 3301, 0, 1, type ? 0 : 15, type, 0, 8};
    reply[size/4] = 0;
    reply[size/4+1] = 8;
    memcpy(out, reply, size+8);
    return size;
}

static int ios_is_voucher(uint32_t port)
{
    return ios_port_is(port, IOS_DEFAULT_BANK_VOUCHER) || ios_port_is(port, IOS_DATA_VOUCHER);
}

static int ios_create_voucher(const uint8_t *recipe, uint32_t size, uint32_t *name)
{
    const uint8_t *data = NULL;
    uint32_t length = 0, priority = 0;
    _Bool bank = 0;
    if (!size) { *name = 0; return 0; }
    while (size) {
        if (size < 16) return 4;
        uint32_t key = read_le32(recipe), command = read_le32(recipe+4);
        uint32_t previous = read_le32(recipe+8), bytes = read_le32(recipe+12);
        if (bytes > size-16) return 4;
        if (previous && !ios_is_voucher(previous)) return 20;
        if (key == 3 && command == 610 && !bytes) bank = 1;
        else if (key == 4 && command == 710) {
            if (bytes != 4) return 4;
            uint32_t raw = read_le32(recipe+16), qos = (raw >> 8) & 0x3fff;
            uint32_t relative = raw & 255;
            priority = qos && qos <= 32 && !(qos & (qos-1)) ?
                       (qos << 8) | (relative >= 240 ? relative : 255) : 0;
        } else if (key == 7 && command == 211) {
            data = recipe+16;
            length = bytes;
        } else if (command == 2) { /* MACH_VOUCHER_ATTR_REMOVE */
            if (bytes || (!key || (key > 7 && key != UINT32_MAX))) return 4;
            struct ios_port *source = previous ? &ios_ports[(previous>>8)-1] : NULL;
            if ((key == UINT32_MAX || key == 3) && (!source ||
                bank == (source->kind == IOS_DEFAULT_BANK_VOUCHER || source->voucher_bank))) bank = 0;
            if ((key == UINT32_MAX || key == 4) && (!source || priority == source->voucher_priority))
                priority = 0;
            if ((key == UINT32_MAX || key == 7) && (!source ||
                (length == source->voucher_size && (!length || !memcmp(data,source->voucher_data,length))))) {
                data = NULL;
                length = 0;
            }
        } else if (command == 1 && !bytes) {
            struct ios_port *source = previous ? &ios_ports[(previous >> 8)-1] : NULL;
            if (key == UINT32_MAX || key == 3)
                bank = source && (source->kind == IOS_DEFAULT_BANK_VOUCHER || source->voucher_bank);
            if (key == UINT32_MAX || key == 4) priority = source ? source->voucher_priority : 0;
            if (key == UINT32_MAX || key == 7) {
                data = source ? source->voucher_data : NULL;
                length = source ? source->voucher_size : 0;
            }
        } else {
            if (getenv("LUNARIA_TRACE_SVC"))
                fprintf(stderr,"[ios] unsupported voucher key=%u command=%u previous=%#x content=%u\n",
                        key,command,previous,bytes);
            return -1;
        }
        recipe += 16 + bytes;
        size -= 16 + bytes;
    }
    if (!length && !priority && bank) {
        *name = ios_port_acquire(IOS_DEFAULT_BANK_VOUCHER);
        return *name ? 0 : 3;
    }
    for (uint32_t i = 0; i < ios_port_count; i++) {
        struct ios_port *port = &ios_ports[i];
        if (port->kind == IOS_DATA_VOUCHER && bank == port->voucher_bank &&
            priority == port->voucher_priority && length == port->voucher_size && (!length || !memcmp(data, port->voucher_data, length))) {
            if (port->send_refs < 65535) port->send_refs++;
            *name = ((i+1) << 8) | 3;
            return 0;
        }
    }
    uint8_t *copy = length ? malloc(length) : NULL;
    if (length && !copy) return 3;
    if (length) memcpy(copy, data, length);
    *name = ios_port_acquire(IOS_DATA_VOUCHER);
    if (!*name) { free(copy); return 3; }
    struct ios_port *port = &ios_ports[(*name >> 8)-1];
    port->voucher_data = copy;
    port->voucher_size = length;
    port->voucher_bank = bank;
    port->voucher_priority = priority;
    return 0;
}

static uint32_t ios_timer_create(void)
{
    uint32_t name = ios_port_acquire(IOS_RECEIVE);
    if (name) {
        struct ios_port *port = &ios_ports[(name >> 8)-1];
        port->timer = 1;
        port->send_refs = 0;
    }
    return name;
}

extern void arm_exec_a64_image_wake_port(uint32_t);

static int ios_mach_work_pending;

static void ios_wake_receivers(uint32_t name)
{
    ios_mach_work_pending = 1;
    arm_exec_a64_image_wake_port(name);
    for (uint32_t i = 0; i < ios_port_count; i++)
        for (struct ios_port_member *m = ios_ports[i].members; m; m = m->next)
            if (m->name == name) arm_exec_a64_image_wake_port(((i+1)<<8)|3);
}


static void ios_mach_knote_vanish(uint32_t name);
#ifdef __linux__
static void ios_link_revoke(struct ios_port *port);
#endif

static uint32_t ios_drop_receive(uint32_t name, int timer_only)
{
    if ((name & 255) != 3 || !(name >> 8) || (name >> 8) > ios_port_count) return 15;
    struct ios_port *port = &ios_ports[(name >> 8)-1];
    if (port->kind == IOS_PORT_UNUSED) return 15;
    if (!ios_port_is(name, IOS_RECEIVE) && !ios_port_is(name, IOS_REPLY)) return 17;
    if (timer_only && !port->timer) return 4;
    uint32_t backup = port->destruction_notify;
    if (backup && backup != name &&
        (ios_port_is(backup, IOS_RECEIVE) || ios_port_is(backup, IOS_REPLY))) {
        uint32_t words[] = {0x80001200, 40, 0, backup, 0, 69, 1, name, 0, 16u << 16};
        struct ios_queued_message *m = malloc(sizeof *m + sizeof words);
        if (!m) return 6;
        m->next = NULL;
        m->size = sizeof words;
        m->sender_pid = (uint32_t)getpid();
        m->sender_uid = ios_uid;
        m->sender_gid = ios_gid;
        m->local_rights = 0;
        m->received_right = name;
        memcpy(m->bytes, words, sizeof words);
        struct ios_port *destination = &ios_ports[(backup >> 8)-1];
        if (destination->last) destination->last->next = m;
        else destination->first = m;
        destination->last = m;
        destination->queued++;
        port->receive_transferred = 1;
        port->destruction_notify = 0;
        ios_wake_receivers(backup);
    }
    for (uint32_t i = 0; i < ios_port_count; i++) {
        struct ios_port_member **link = &ios_ports[i].members;
        while (*link && (*link)->name != name) link = &(*link)->next;
        if (*link) {
            struct ios_port_member *old = *link;
            *link = old->next;
            free(old);
        }
    }
    ios_mach_knote_vanish(name);
    if (port->receive_transferred) return 0;
#ifdef __linux__
    ios_link_revoke(port);
#endif
    while (port->first) {
        struct ios_queued_message *old = port->first;
        port->first = old->next;
        free(old);
    }
    ios_port_retire(port);
    return 0;
}

static uint32_t ios_port_destruct(uint32_t task, uint32_t name, int32_t delta, uint64_t guard)
{
    if (!ios_port_is(task, IOS_TASK)) return 4;
    uint32_t index = name >> 8;
    if ((name & 255) != 3 || !index || index > ios_port_count) return 15;
    struct ios_port *port = &ios_ports[index-1];
    if (port->kind == IOS_PORT_UNUSED) return 15;
    if ((!ios_port_is(name, IOS_RECEIVE) && !ios_port_is(name, IOS_REPLY)) ||
        (delta && !port->send_refs)) return 17;
    if (delta > 0 || (int64_t)delta + port->send_refs < 0) return 18;
    if ((port->options & 1) && port->context != guard) return 4;
    uint32_t refs = port->send_refs;
    if (refs < 65535 || delta == -65535) refs += delta;
    uint32_t error = ios_drop_receive(name, 0);
    if (!error) {
        port->send_refs = refs;
        if (refs && port->kind == IOS_PORT_UNUSED) port->kind = IOS_DEAD_NAME;
    }
    return error;
}

static uint32_t ios_port_set_refs(uint32_t task, uint32_t name, int32_t delta)
{
    if (!ios_port_is(task, IOS_TASK)) return 4;
    if (!ios_port_is(name, IOS_PORT_SET)) return 17;
    if (!delta) return 0;
    if (delta != -1) return 18; /* KERN_INVALID_VALUE */
    struct ios_port *port = &ios_ports[(name >> 8)-1];
    while (port->members) {
        struct ios_port_member *m = port->members;
        port->members = m->next;
        free(m);
    }
    port->kind = IOS_PORT_UNUSED;
    port->send_refs = 0;
    return 0;
}

static uint32_t ios_port_set_limit(uint32_t name, uint32_t count, uint32_t limit)
{
    if (!ios_port_is(name, IOS_RECEIVE) && !ios_port_is(name, IOS_REPLY)) return 17;
    if (!count || limit > 1024) return 4;
    ios_ports[(name >> 8)-1].queue_limit = limit;
    return 0;
}

static int ios_last_sender(struct ios_port *port);
static uint32_t ios_port_send_refs(uint32_t task, uint32_t name, int32_t delta, int deallocate)
{
    uint32_t index = name >> 8;
    if (!ios_port_is(task, IOS_TASK)) return 4;
    if (deallocate && (!name || name == UINT32_MAX)) return 0;
    if ((name & 255) != 3 || !index || index > ios_port_count) return 15;
    struct ios_port *port = &ios_ports[index-1];
    if (!port->send_refs) return (port->kind == IOS_REPLY || port->kind == IOS_RECEIVE) ? 17 : 15;
    int64_t refs = (int64_t)port->send_refs + delta;
    if (refs < 0 || refs > 65535) return 19;
    port->send_refs = (uint32_t)refs;
    if (!refs && delta < 0 && ios_last_sender(port)) return 6;
    if (!refs && delta < 0) ios_port_reap(port);
    return 0;
}

static int ios_port_construct(uint32_t flags, uint32_t limit, uint64_t context, uint32_t *name)
{
    if (flags & ~0x7fu) return -1;
    if (!(flags & 2)) limit = 5;
    if (limit > 1024) return 4;
    *name = ios_port_acquire(IOS_RECEIVE);
    if (!*name) return 3;
    struct ios_port *port = &ios_ports[(*name >> 8)-1];
    port->send_refs = !!(flags & 0x10);
    port->make_send_count = port->send_refs;
    port->options = flags;
    port->context = context;
    port->queue_limit = limit;
    return 0;
}

static int ios_task_special_port(uint32_t which, uint32_t *port)
{
    switch (which) {
    case 1: *port = ios_port_acquire(IOS_TASK); break;
    case 2: *port = ios_port_acquire(IOS_HOST); break;
    case 4: *port = ios_port_acquire(IOS_BOOTSTRAP); break;
    case 10:
        *port = ios_debug_control_port;
        if (*port && ios_ports[(*port >> 8)-1].send_refs < 65535)
            ios_ports[(*port >> 8)-1].send_refs++;
        return 0;
    default: return -1;
    }
    return *port ? 0 : -1;
}

static size_t ios_priority_reply(uint32_t words[20], uint32_t port, uint32_t capacity)
{
    static const uint32_t priorities[] = {80, 80, 64, 31, 0, 0, 0, 79};
    uint32_t size = capacity < 8 ? 36 : 72;
    uint32_t header[] = {18u << 8, size, 0, port, 0, 300, 0, 1, capacity < 8 ? 5u : 0u};
    memcpy(words, header, sizeof header);
    if (capacity >= 8) {
        words[9] = 8;
        memcpy(words+10, priorities, sizeof priorities);
    }
    words[size/4] = 0;
    words[size/4+1] = 8;
    return size+8;
}

uint32_t ios_task_self_port(void) { return ios_port_acquire(IOS_TASK); }
static void mach_host_port(uint32_t *r) { r[0] = ios_port_acquire(IOS_HOST); }
static void mach_host_page_size(uint32_t *r)
{
    if (!ios_port_is(r[0], IOS_HOST) || !r[1]) { r[0] = 4; return; }
    arm_exec_write32(r[1], 4096);
    r[0] = 0;
}
extern void *arm_exec_a32_host_ptr(uint32_t address);
extern uint64_t arm_exec_a32_image_virtual_size(void);
static int64_t resident_bytes32(void)
{
    /* The guest's 4 GiB virtual arena is demand paged by the host. */
    long page = sysconf(_SC_PAGESIZE);
    if (page <= 0) return -1;
    unsigned char resident[8192];
    uint64_t used = 0, extent = UINT64_C(1) << 32;
    for (uint64_t at = 0; at < extent;) {
        size_t bytes = sizeof resident * (size_t)page;
        if (bytes > extent - at) bytes = extent - at;
        if (luna_os_residency(arm_exec_a32_host_ptr((uint32_t)at), bytes, resident)) {
            return -1;
        }
        for (size_t i = 0; i < bytes / page; i++) used += resident[i] & 1;
        at += bytes;
    }
    return used * page;
}
static void mach_task_info(uint32_t *r)
{
    if (!ios_port_is(r[0],IOS_TASK)) { r[0]=4; return; }
    if (r[1]!=4 || !r[2] || !r[3] || arm_exec_read32(r[3])<8) { r[0]=4; return; }
    int64_t resident=resident_bytes32();
    if (resident<0) { r[0]=5; return; }
    uint32_t basic[8]={0};
    basic[1]=(uint32_t)arm_exec_a32_image_virtual_size();
    basic[2]=(uint32_t)resident;
    basic[7]=1; /* POLICY_TIMESHARE */
    memcpy(arm_exec_a32_host_ptr(r[2]),basic,sizeof basic);
    arm_exec_write32(r[3],8);
    r[0]=0;
}
static void mach_host_statistics(uint32_t *r)
{
    if (!ios_port_is(r[0], IOS_HOST)) { r[0] = 22; return; }
    if (r[1] != 2 || !r[2] || !r[3]) { r[0] = 4; return; }
    uint32_t count = arm_exec_read32(r[3]);
    if (count < 12) { r[0] = 5; return; }
    count = count >= 15 ? 15 : count >= 14 ? 14 : 12;
    uint32_t words[15] = {0};
    int64_t resident=resident_bytes32();
    if (resident<0) { r[0]=5; return; }
    uint32_t total = ios_a7_memory_size / 4096;
    uint32_t active = (uint32_t)(resident / 4096);
    words[1] = active > total ? total : active;
    words[0] = total - words[1];
    for (uint32_t i = 0; i < count; i++) arm_exec_write32(r[2] + 4*i, words[i]);
    arm_exec_write32(r[3], count);
    r[0] = 0;
}
extern uint32_t arm_exec_a32_image_threads(uint32_t *, uint32_t);
extern int arm_exec_a32_image_thread_usage(uint32_t, uint64_t *, int *);
static uint32_t ios_current_thread_port(uint32_t, int);
extern void arm_exec_a32_image_deallocate(uint32_t, uint64_t);
static uint32_t mach_deallocate32(uint32_t task,uint64_t address,uint64_t size)
{
    if (!ios_port_is(task,IOS_TASK)) return 4;
    if (address>UINT32_MAX || size>(UINT64_C(1)<<32)-address) return 1;
    if (size) arm_exec_a32_image_deallocate((uint32_t)address & ~4095u,
                                            (address+size+4095)&~UINT64_C(4095));
    return 0;
}
static void mach_vm_deallocate32(uint32_t *r) { r[0]=mach_deallocate32(r[0],r[1],r[2]); }
static void mach_port_deallocate32(uint32_t *r) { r[0]=ios_port_send_refs(r[0],r[1],-1,1); }
static void mach_task_threads(uint32_t *r)
{
    if (!ios_port_is(r[0],IOS_TASK) || !r[1] || !r[2]) { r[0]=4; return; }
    uint32_t count=arm_exec_a32_image_threads(NULL,0), address=0;
    uint32_t size=(count*4+4095)&~4095u;
    if (arm_exec_a32_image_map(&address,size,4095,1,3)) { r[0]=3; return; }
    uint32_t *list=arm_exec_a32_host_ptr(address);
    arm_exec_a32_image_threads(list,count);
    for (uint32_t i=0; i<count; i++) list[i]=ios_current_thread_port(list[i],1);
    arm_exec_write32(r[1],address);
    arm_exec_write32(r[2],count);
    r[0]=0;
}
static void mach_thread_info(uint32_t *r)
{
    if (!ios_port_is(r[0],IOS_THREAD) || r[1]!=3 || !r[2] || !r[3] ||
        arm_exec_read32(r[3])<10) { r[0]=4; return; }
    uint64_t cpu;
    int waiting;
    if (!arm_exec_a32_image_thread_usage(ios_ports[(r[0]>>8)-1].thread_id,&cpu,&waiting)) { r[0]=37; return; }
    uint32_t basic[10]={0};
    basic[0]=cpu/1000000000; basic[1]=(cpu/1000)%1000000;
    basic[5]=1; basic[6]=waiting ? 3 : 1;
    memcpy(arm_exec_a32_host_ptr(r[2]),basic,sizeof basic);
    arm_exec_write32(r[3],10);
    r[0]=0;
}
static const uint8_t *main_image32;
static size_t main_length32;
static uint32_t main_path32;

static void mach_dladdr(uint32_t *r)
{
    const uint8_t *image = main_image32, *symbols = NULL;
    uint32_t symbol_count = 0, string_offset = 0, string_size = 0;
    uint32_t address = r[0], output = r[1], header = 0, strings = 0;
    int contains = 0;
    r[0] = 0;
    if (!image || !output) return;
    const uint8_t *cmd = image + 28;
    for (uint32_t i = 0; i < read_le32(image + 16); i++, cmd += read_le32(cmd + 4)) {
        if (read_le32(cmd) == 2 && read_le32(cmd+4) >= 24) {
            uint32_t off = read_le32(cmd+8);
            symbol_count = read_le32(cmd+12);
            string_offset = read_le32(cmd+16);
            string_size = read_le32(cmd+20);
            if (cache_range(main_length32, off, (uint64_t)symbol_count * 12) &&
                cache_range(main_length32, string_offset, string_size)) symbols = image + off;
        }
    }
    cmd = image + 28;
    for (uint32_t i = 0; i < read_le32(image+16); i++, cmd += read_le32(cmd+4)) {
        if (read_le32(cmd) != 1 || !read_le32(cmd+44)) continue;
        uint32_t va = read_le32(cmd+24), off = read_le32(cmd+32), len = read_le32(cmd+36);
        if (!off && len) header = va;
        if (address >= va && address - va < read_le32(cmd+28)) contains = 1;
        if (string_offset >= off && cache_range(len, string_offset-off, string_size))
            strings = va + string_offset-off;
    }
    if (!contains) return;
    uint32_t best = 0, name = 0;
    for (uint32_t i = 0; symbols && strings && i < symbol_count; i++) {
        const uint8_t *n = symbols + 12 * (size_t)i;
        if ((n[4] & 0xee) != 0xe) continue; /* defined section symbol, excluding STAB */
        uint32_t value = read_le32(n+8), index = read_le32(n);
        if (value <= address && value >= best && index < string_size &&
            memchr(image + string_offset + index, 0, string_size-index)) {
            best = value;
            name = strings + index + (image[string_offset+index] == '_');
        }
    }
    arm_exec_write32(output, main_path32); arm_exec_write32(output+4, header);
    arm_exec_write32(output+8, name); arm_exec_write32(output+12, best);
    r[0] = 1;
}
static void mach_sysctl32(uint32_t *);
IOS_NARROW(mach_host_port) IOS_NARROW(mach_host_page_size) IOS_NARROW(mach_host_statistics) IOS_NARROW(mach_dladdr)
IOS_NARROW(mach_task_info) IOS_NARROW(mach_task_threads) IOS_NARROW(mach_thread_info)
IOS_NARROW(mach_vm_deallocate32) IOS_NARROW(mach_port_deallocate32) IOS_NARROW(mach_sysctl32)
static void ios_mach_imports(void)
{
    static const char *const names[] = { "_mach_host_self", "_host_page_size", "_host_statistics", "_dladdr", "_task_info", "_task_threads", "_thread_info", "_vm_deallocate", "_mach_port_deallocate", "_sysctl" };
    static const ios_host_fn_t functions[] = { mach_host_port_wide, mach_host_page_size_wide, mach_host_statistics_wide, mach_dladdr_wide, mach_task_info_wide, mach_task_threads_wide, mach_thread_info_wide, mach_vm_deallocate32_wide, mach_port_deallocate32_wide, mach_sysctl32_wide };
    ios_host_add_functions(names, functions, sizeof names / sizeof *names);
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
        uint32_t reply[12];
        size_t size = ios_port_type_reply(arm_exec_read32(msg+32), r[4], reply);
        if (r[3] < size+8) { r[0] = 0x10004004; return 0; }
        for (unsigned i = 0; i < size/4+2; i++) arm_exec_write32(msg+4*i, reply[i]);
        r[0] = 0;
        return 0;
    }
    if (id == 3218 && r[2] >= 44 && ios_port_is(dest, IOS_TASK) &&
        arm_exec_read32(msg) == 0x1513 && arm_exec_read32(msg+36) == 1 &&
        (uint64_t)arm_exec_read32(msg+40) * 4 == r[2] - 44) { /* mach_port_set_attributes, LIMITS_INFO */
        uint32_t port = arm_exec_read32(msg+32);
        uint32_t limit = r[2] >= 48 ? arm_exec_read32(msg+44) : 0;
        return_code = ios_port_set_limit(port, arm_exec_read32(msg+40), limit);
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
            if (ios_task_special_port(arg, &port)) return -1;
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
    uint32_t words[20];
    size_t bytes = ios_priority_reply(words, r[4], arm_exec_read32(msg+36));
    if (r[3] < bytes) { r[0] = 0x10004004; return 0; }
    for (size_t off = 0; off < bytes; off += 4) arm_exec_write32(msg+off, words[off/4]);
    r[0] = 0;
    return 0;
}

extern void arm_exec_a32_set_thread_pointer(uint32_t);
extern uint32_t arm_exec_a32_stack_top(void);

struct ios_pthread_registration {
    uint64_t start, workqueue_start;
    uint32_t size, tsd_offset;
    uint64_t queue_offset;
    uint32_t serialno_offset, manager_priority, manager_tid;
    uint32_t manager_port;
    int workqueue_open, kevent_delivery;
    int registered;
};

static struct ios_pthread_registration ios_pthread;
/* libpthread uses the default and maintenance bits to select its QoS encoding. */
enum { ios_pthread_features = 0x40000000 | 0x10 | 0x40 | 0x03 };

/* Both Darwin ABIs use the same packed registration-data layout. */
static void ios_pthread_registration_data(struct ios_pthread_registration *reg, uint8_t data[28])
{
    reg->queue_offset = read_le64(data + 8);
    if (read_le64(data) > 24 && read_le32(data + 24) < reg->size)
        reg->tsd_offset = read_le32(data + 24);
    memset(data, 0, 8);
    data[0] = 28;
    const uint64_t main_priority = 0x8ff; /* QOS_CLASS_DEFAULT, relative priority zero */
    memcpy(data + 16, &main_priority, sizeof main_priority);
}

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
        ios_pthread_registration_data(&reg, data);
        for (size_t i = 0; i < n; i++) {
            uint32_t addr = r[3] + i, shift = 8 * (addr & 3);
            uint32_t word = arm_exec_read32(addr & ~3u);
            arm_exec_write32(addr & ~3u, (word & ~(255u << shift)) | ((uint32_t)data[i] << shift));
        }
    }
    ios_pthread = reg;
    return 0;
}

static int ios_workq_init(unsigned syscall_no, uint32_t operation,
                          uint32_t argument, uint32_t flags)
{
    if (!ios_pthread.registered) return 22;
    if (syscall_no == 367) {
        if (!ios_pthread.workqueue_open) ios_pthread.manager_priority = 0x020010ff;
        ios_pthread.workqueue_open = 1;
    }
    else if (operation == 0x10) {
        ios_pthread.serialno_offset = argument;
        ios_pthread.kevent_delivery = flags & 1;
    } else if (operation == 0x80) {
        if (!ios_pthread.workqueue_open) return 22;
        uint32_t priority = argument & 0xffffff;
        if (argument & 0x20000000) priority |= 0x22000000;
        else {
            uint32_t qos = priority >> 8;
            priority = qos && qos <= 32 && !(qos & (qos-1)) ? (qos << 8) | 0xff : 0;
            priority |= 0x02000000;
        }
        if (priority > ios_pthread.manager_priority) ios_pthread.manager_priority = priority;
    } else return -1;
    return 0;
}

/* Guest descriptors have a private namespace. Zero denotes a free host slot. */
enum { ios_nofile_default = 256 };
static int ios_fds[ios_nofile_default];
static _Bool ios_fd_data_volume[ios_nofile_default];
static _Bool ios_necp_fd[ios_nofile_default];
struct ios_necp_client {
    struct ios_necp_client *next;
    uint8_t id[16];
    _Bool unread;
    size_t size;
    uint8_t parameters[];
};
static struct ios_necp_client *ios_necp_clients[ios_nofile_default];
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

/* The firmware DeviceTree uses little-endian node counts and 4-byte
 * aligned property records. Registry ports refer to stable node offsets. */
static const uint8_t *ios_tree;
static size_t ios_tree_size;

static int ios_tree_walk(size_t *cursor, const char *path, unsigned depth, size_t *match)
{
    size_t node = *cursor;
    if (depth > 128 || ios_tree_size - node < 8) return -1;
    uint32_t properties = read_le32(ios_tree + node);
    uint32_t children = read_le32(ios_tree + node + 4);
    *cursor += 8;
    const char *name = NULL;
    for (uint32_t i = 0; i < properties; i++) {
        if (ios_tree_size - *cursor < 36) return -1;
        const uint8_t *property = ios_tree + *cursor;
        uint32_t length = read_le32(property + 32) & 0x7fffffff;
        size_t aligned = (length + 3u) & ~3u;
        *cursor += 36;
        if (aligned > ios_tree_size - *cursor) return -1;
        if (!memcmp(property, "name", 5) && memchr(property+36, 0, length))
            name = (const char *)property + 36;
        *cursor += aligned;
    }
    if (depth && path) {
        size_t length = strcspn(path, "/");
        if (!name || strlen(name) != length || memcmp(path, name, length)) path = NULL;
        else path += length;
    }
    if (path && (!*path || luna_streq(path, "/"))) { *match = node; return 1; }
    const char *next = path && *path == '/' ? path + 1 : NULL;
    for (uint32_t i = 0; i < children; i++) {
        int found = ios_tree_walk(cursor, next, depth + 1, match);
        if (found) return found;
    }
    return 0;
}

/* The A7 AGX personality attaches to the s5l8960x GPU in the device tree. */
static int ios_has_a7_accelerator(void)
{
    size_t cursor = 0, offset;
    if (!ios_tree || ios_tree_walk(&cursor, "/arm-io/sgx", 0, &offset) != 1) return 0;
    const uint8_t *node = ios_tree + offset, *prop = node + 8;
    for (uint32_t i = 0; i < read_le32(node); i++) {
        uint32_t size = read_le32(prop+32) & 0x7fffffff;
        if (!memcmp(prop, "compatible", 11) && size == sizeof("gpu,s5l8960x") &&
            !memcmp(prop+36, "gpu,s5l8960x", size)) return 1;
        prop += 36 + ((size+3) & ~3u);
    }
    return 0;
}

static uint32_t ios_registry_lookup(const char *path)
{
    if (!ios_tree || strncmp(path, "IODeviceTree:/", 14)) return 0;
    size_t cursor = 0, offset;
    if (ios_tree_walk(&cursor, path + 13, 0, &offset) != 1) return 0;
    for (uint32_t i = 0; i < ios_port_count; i++) {
        struct ios_port *port = &ios_ports[i];
        if (port->kind == IOS_REGISTRY_ENTRY && port->send_refs && port->registry_offset == offset) {
            if (port->send_refs < 65535) port->send_refs++;
            return ((i + 1) << 8) | 3;
        }
    }
    uint32_t name = ios_port_acquire(IOS_REGISTRY_ENTRY);
    if (name) ios_ports[(name >> 8)-1].registry_offset = offset;
    return name;
}

static int ios_root_fd = -1;


static char ios_container_path[128];

static int ios_child_dir(int parent, const char *name)
{
    if (mkdirat(parent, name, 0700) && errno != EEXIST) return -1;
    return openat(parent, name, O_DIRECTORY | O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
}

static int ios_make_container(const char *const *parts, unsigned nparts, const char *identifier,
                              char *path, size_t path_size);

static int ios_install_data_container(const char *identifier)
{
    static const char *const parts[] = {"private","var","mobile","Containers","Data","Application"};
    return ios_make_container(parts, sizeof parts / sizeof *parts, identifier, ios_container_path, sizeof ios_container_path);
}

/* A container is <parts>/<name-based UUID of the identifier>, created with Documents, Library and tmp. */
static int ios_make_container(const char *const *parts, unsigned nparts, const char *identifier,
                              char *path, size_t path_size)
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
    int dir = dup(ios_root_fd);
    size_t used = 0;
    for (unsigned i = 0; dir >= 0 && i <= nparts; i++) {
        const char *part = i < nparts ? parts[i] : uuid;
        int child = ios_child_dir(dir, part);
        close(dir);
        dir = child;
        used += snprintf(path+used, used < path_size ? path_size-used : 0, "/%s", part);
    }
    if (dir < 0) return -1;
    const char *subdirs[] = {"Documents", "Library", "tmp"};
    for (unsigned i = 0; i < sizeof subdirs / sizeof *subdirs; i++) {
        int child = ios_child_dir(dir, subdirs[i]);
        if (child < 0) { close(dir); return -1; }
        close(child);
    }
    close(dir);
    return used < path_size ? 0 : -1;
}

/* devfs: the character devices an app uses are the host's own. */
static int ios_is_device(const char *path)
{
    static const char *const devices[] = { "/dev/null", "/dev/zero", "/dev/random", "/dev/urandom" };
    for (unsigned i = 0; i < sizeof devices / sizeof *devices; i++) if (!strcmp(path, devices[i])) return 1;
    return 0;
}

static int ios_open_in_root(int root, const char *path, int flags)
{
    if (ios_is_device(path)) return open(path, flags | O_CLOEXEC);
#ifdef __linux__
    if (root >= 0) {
        struct open_how how = { .flags = (unsigned)flags | O_CLOEXEC,
                                .resolve = RESOLVE_IN_ROOT | RESOLVE_NO_MAGICLINKS };
        return syscall(SYS_openat2, root, path, &how, sizeof how);
    }
#else
    (void)path; (void)flags;
#endif
    errno = ENOENT;
    return -1;
}

static int ios_root_open(const char *path, int flags)
{
    return ios_open_in_root(ios_root_fd, path, flags);
}

static uint8_t ios_fd_cloexec[ios_nofile_default];

static struct ios_fd_guard {
    uint64_t id;
    uint32_t attrs;
    unsigned clofork;
} ios_fd_guards[ios_nofile_default];

static int ios_fd_guard_violation(unsigned slot, const char *operation)
{
    fprintf(stderr, "[ios] EXC_GUARD: fd %u %s guard=%#llx\n", slot, operation,
            (unsigned long long)ios_fd_guards[slot].id);
    return -1;
}

static int ios_install_fd(int fd, int cloexec)
{
    size_t i = 0;
    while (i < ios_nofile_default && ios_fds[i]) i++;
    if (i == ios_nofile_default) { close(fd); return -24; }
    ios_fd_guards[i] = (struct ios_fd_guard){0};
    ios_fd_cloexec[i] = !!cloexec;
    ios_fd_data_volume[i] = 0;
    ios_fds[i] = fd + 1;
    return (int)i;
}

static int ios_open_path64(const char *, int);

static int ios_data_volume(const char *path)
{
    if (!strncmp(path, "/private/", 9)) path += 8;
    return !strncmp(path, "/var/", 5) || luna_streq(path, "/var");
}

#ifdef __linux__
static int ios_fd_guest_path64(int fd, char path[1024]);

/* System-volume symlinks can lead onto the writable volume. Resolve the
 * existing vnode, or its parent when creating a new entry, inside the image. */
static int ios_resolve_volume_path(const char *path, int flags, char resolved[1024])
{
    int fd = ios_root_open(path,O_PATH | (flags & O_NOFOLLOW));
    const char *leaf = NULL;
    if (fd < 0 && errno == ENOENT) {
        leaf = strrchr(path,'/');
        if (!leaf || leaf == path || !leaf[1]) return -1;
        size_t len = (size_t)(leaf-path);
        if (len >= 1024) { errno = ENAMETOOLONG; return -1; }
        memcpy(resolved,path,len);
        resolved[len] = 0;
        fd = ios_root_open(resolved,O_PATH | O_DIRECTORY);
    }
    if (fd < 0) return -1;
    int error = ios_fd_guest_path64(fd,resolved);
    close(fd);
    if (error) { errno = error == -63 ? ENAMETOOLONG : ENOENT; return -1; }
    if (leaf) {
        size_t len = strlen(resolved), tail = strlen(leaf);
        if (len+tail >= 1024) { errno = ENAMETOOLONG; return -1; }
        memcpy(resolved+len,leaf,tail+1);
    }
    return 0;
}

static int ios_open_data64(const char *path, int flags, mode_t mode)
{
    char resolved[1024];
    if (!ios_data_volume(path)) {
        if (ios_resolve_volume_path(path,flags,resolved)) return -1;
        path = resolved;
    }
    if (!strncmp(path, "/private/", 9) && ios_data_volume(path)) path += 8;
    const char *mount = ios_host_data_virtual();
    size_t len = strlen(mount);
    if (strncmp(path, mount, len) || (path[len] && path[len] != '/')) {
        if (!ios_data_volume(path)) { errno = EROFS; return -1; }
        /* A system daemon is not sandboxed: it writes the data volume (/var) of the device image. */
        if (!ios_main_member || ios_main_member[0] != '/' || ios_main_manifest) { errno = EACCES; return -1; }
        int root = ios_root_open("/private/var",O_DIRECTORY | O_PATH);
        if (root < 0) return -1;
        const char *relative = path+4;
        while (*relative == '/') relative++;
        struct open_how volume = { .flags = (unsigned)flags | O_CLOEXEC, .mode = mode,
                                   .resolve = RESOLVE_BENEATH | RESOLVE_NO_MAGICLINKS };
        int fd = syscall(SYS_openat2,root,*relative ? relative : ".",&volume,sizeof volume);
        int error = errno;
        close(root);
        errno = error == EXDEV ? EACCES : error;
        return fd;
    }
    char host[PATH_MAX];
    ios_host_path(mount, host, sizeof host);
    int root = open(host, O_DIRECTORY | O_PATH | O_CLOEXEC);
    if (root < 0) return -1;
    path += len;
    while (*path == '/') path++;
    struct open_how how = { .flags = (unsigned)flags | O_CLOEXEC, .mode = mode,
                            .resolve = RESOLVE_BENEATH | RESOLVE_NO_MAGICLINKS };
    int fd = syscall(SYS_openat2, root, *path ? path : ".", &how, sizeof how);
    int error = errno;
    close(root);
    errno = error == EXDEV ? EACCES : error;
    return fd;
}
#endif

/* Files the user picked: the sandbox lets the app read exactly these, as a security-scoped URL does. */
#define IOS_GRANTS 16
static char ios_grants[IOS_GRANTS][1024];
static unsigned ios_grant_count;
void ios_host_grant_file(const char *path)
{
    for (unsigned i = 0; i < ios_grant_count; i++) if (!strcmp(ios_grants[i], path)) return;
    if (ios_grant_count < IOS_GRANTS && strlen(path) < sizeof ios_grants[0]) strcpy(ios_grants[ios_grant_count++], path);
}
static int ios_file_granted(const char *path)
{
    for (unsigned i = 0; i < ios_grant_count; i++) if (!strcmp(ios_grants[i], path)) return 1;
    return 0;
}

static int ios_open_file(const char *path, uint32_t flags, int wide, mode_t create_mode, unsigned protection)
{
    /* O_EVTONLY affects vnode reference accounting, not the access mode. */
    uint32_t allowed = 3u | 4u | 0x8000u | 0x100u | 0x100000u | 0x1000000u;
    if (wide) allowed |= 8u | 0xe00u;
    if ((flags & 3) == 3 || (flags & ~allowed)) return -22;
    int mode = (flags & 3) | O_CLOEXEC | ((flags & 4) ? O_NONBLOCK : 0) |
               ((flags & 0x100) ? O_NOFOLLOW : 0) | ((flags & 0x100000) ? O_DIRECTORY : 0);
    if (flags & 8) mode |= O_APPEND;
    if (flags & 0x200) mode |= O_CREAT;
    if (flags & 0x400) mode |= O_TRUNC;
    if (flags & 0x800) mode |= O_EXCL;
    int fd;
    if (luna_streq(path, "/dev/random") || luna_streq(path, "/dev/urandom") ||
        luna_streq(path, "/dev/null") || luna_streq(path, "/dev/zero"))
        fd = open(path, mode, create_mode & 0777);
#ifdef __linux__
    else if (wide && ((flags & 3) || (mode & (O_CREAT | O_TRUNC)))) {
        if ((mode & O_CREAT) && protection != UINT32_MAX) {
            /* The vnode creation attributes apply only to a newly created file. */
            if (!protection || protection > 6) return -22;
            fd = ios_open_data64(path, mode | O_EXCL, create_mode & 0777);
            if (fd >= 0) {
                if (fsetxattr(fd, "user.lunaria.protection-class",
                                                &protection, sizeof protection, 0)) {
                    int error = errno;
                    close(fd);
                    return -error;
                }
            } else if (errno == EEXIST && !(mode & O_EXCL))
                fd = ios_open_data64(path, mode & ~O_CREAT, 0);
        } else fd = ios_open_data64(path, mode, (mode & O_CREAT) ? create_mode & 0777 : 0);
    }
#endif
    else if ((flags & 3) != 0) return -30;
    else if (wide && ios_file_granted(path)) fd = open(path, mode);
    else fd = wide ? ios_open_path64(path, mode) : ios_root_open(path, mode);
    if (fd < 0) return errno == ELOOP ? -62 : -errno;
    int slot = ios_install_fd(fd, flags & 0x1000000u);
    if (slot >= 0) {
        ios_fd_data_volume[slot] = ios_data_volume(path);
#ifdef __linux__
        if (wide && !ios_fd_data_volume[slot]) {
            char resolved[1024];
            if (!ios_fd_guest_path64(fd,resolved))
                ios_fd_data_volume[slot] = ios_data_volume(resolved);
        }
#endif
    }
    return slot;
}

static int ios_errno(int);
static void file_result32(uint32_t *r, int64_t result)
{
    if (result < 0) { ios_host_set_errno((int)-result); result = -1; }
    r[0] = (uint32_t)result;
}
static void file_open32(uint32_t *r)
{
    char path[1024];
    if (!r[0]) { file_result32(r, -14); return; }
    if (ios_host_absolute(arm_exec_a32_host_ptr(r[0]), path))
        file_result32(r, -ios_errno(errno));
    else file_result32(r, ios_open_file(path, r[1], 1, r[2], UINT32_MAX));
}
static int file_fd32(uint32_t fd)
{
    return fd < ios_nofile_default ? ios_fds[fd] - 1 : -1;
}
static void file_close32(uint32_t *r)
{
    int fd = file_fd32(r[0]);
    if (fd < 0) { file_result32(r, -9); return; }
    ios_fds[r[0]] = 0;
    file_result32(r, close(fd) ? -ios_errno(errno) : 0);
}
static void file_read32(uint32_t *r)
{
    ssize_t n = read(file_fd32(r[0]), arm_exec_a32_host_ptr(r[1]), r[2]);
    file_result32(r, n < 0 ? -ios_errno(errno) : n);
}
static void file_write32(uint32_t *r)
{
    ssize_t n = write(file_fd32(r[0]), arm_exec_a32_host_ptr(r[1]), r[2]);
    file_result32(r, n < 0 ? -ios_errno(errno) : n);
}
static void file_lseek32(uint32_t *r)
{
    int64_t pos = (int64_t)((uint64_t)r[2] << 32 | r[1]);
    off_t offset = lseek(file_fd32(r[0]), pos, (int)r[3]);
    if (offset < 0) ios_host_set_errno(ios_errno(errno));
    r[0] = (uint32_t)offset; r[1] = (uint64_t)offset >> 32;
}
static void file_setxattr32(uint32_t *r)
{
#ifdef __linux__
    char path[1024], name[256], proc[64];
    const uint32_t *stack = arm_exec_a32_host_ptr(r[13]);
    unsigned options = stack[1];
    if (!r[0] || !r[1] || (!r[2] && r[3])) { file_result32(r, -14); return; }
    if (stack[0] || (options & ~7u)) { file_result32(r, -22); return; }
    if (snprintf(name, sizeof name, "user.%s", (char *)arm_exec_a32_host_ptr(r[1])) >= (int)sizeof name) {
        file_result32(r, -63); return;
    }
    if (ios_host_absolute(arm_exec_a32_host_ptr(r[0]), path)) {
        file_result32(r, -ios_errno(errno)); return;
    }
    if (!ios_data_volume(path)) { file_result32(r, -30); return; }
    int fd = ios_open_path64(path, O_PATH | O_CLOEXEC | ((options & 1) ? O_NOFOLLOW : 0));
    if (fd < 0) { file_result32(r, -ios_errno(errno)); return; }
    snprintf(proc, sizeof proc, "/proc/self/fd/%d", fd);
    int flags = (options & 2 ? XATTR_CREATE : 0) | (options & 4 ? XATTR_REPLACE : 0);
    int rc = setxattr(proc, name, r[2] ? arm_exec_a32_host_ptr(r[2]) : "", r[3], flags);
    int result = rc ? (errno == ENODATA ? -93 : -ios_errno(errno)) : 0;
    close(fd);
    file_result32(r, result);
#else
    file_result32(r, -45);
#endif
}
IOS_NARROW(file_open32) IOS_NARROW(file_close32) IOS_NARROW(file_read32) IOS_NARROW(file_write32)
IOS_NARROW(file_lseek32) IOS_NARROW(file_setxattr32)
static void ios_file_imports(void)
{
    static const char *const names[] = { "_open", "_close", "_read", "_write", "_lseek", "_setxattr" };
    static const ios_host_fn_t funcs[] = { file_open32_wide, file_close32_wide, file_read32_wide, file_write32_wide, file_lseek32_wide, file_setxattr32_wide };
    ios_host_add_functions(names, funcs, sizeof names / sizeof *names);
}

/* The extracted mobile home and the application data mount are owned by
 * the host account running Lunaria. Expose that owner as the mobile user. */
static void ios_mobile_owner(const char *path, struct stat *st)
{
    if (!strncmp(path,"/private/var/",13)) path += 8;
    const char *data = ios_host_data_virtual();
    size_t n = strlen(data);
    if (!((!strncmp(path,data,n) && (!path[n] || path[n] == '/')) ||
          !strncmp(path,"/var/mobile/Library/",20) || luna_streq(path, "/var/mobile/Library"))) return;
    if (st->st_uid == geteuid()) st->st_uid = 501;
    if (st->st_gid == getegid()) st->st_gid = 501;
}

static int ios_file_access(const char *path, uint32_t mode, int wide)
{
    if (mode & ~7u) return -22;
#ifdef __linux__
    int flags = O_PATH;
#else
    int flags = O_RDONLY;
#endif
    int fd = wide ? ios_open_path64(path, flags) : ios_root_open(path, flags);
    if (fd < 0) return -errno;
    struct stat st;
    int error = fstat(fd, &st) ? -errno : 0;
    close(fd);
    if (error) return error;
    if (wide) ios_mobile_owner(path,&st);
    if (!ios_uid) return !(mode & X_OK) || S_ISDIR(st.st_mode) || (st.st_mode & 0111) ? 0 : -13;
    unsigned shift = st.st_uid == ios_uid ? 6 : st.st_gid == ios_gid ? 3 : 0;
    return (mode & (st.st_mode >> shift)) == mode ? 0 : -13;
}

static int ios_local_socket(uint32_t kind, int protocol)
{
    int type;
    switch (kind) {
    case 1: type = SOCK_STREAM; break;
    case 2: type = SOCK_DGRAM; break;
    case 5: type = SOCK_SEQPACKET; break;
    default: return -44;
    }
    int fd = socket(AF_UNIX, type | SOCK_CLOEXEC, protocol);
    return fd >= 0 ? ios_install_fd(fd, 0) :
                 errno == EPROTONOSUPPORT ? -43 : -errno;
}

static int ios_device_open(uint32_t address, uint32_t flags)
{
    char path[1024];
    int error = ios_guest_path(address, path);
    return error ? error : ios_open_file(path, flags, 0, 0, UINT32_MAX);
}

#ifdef __linux__
static int ios_connect_dnssd(int guest_fd);
static int ios_local_connect(uint32_t slot, const uint8_t *address, size_t len)
{
    if (slot >= ios_nofile_default || !ios_fds[slot]) return -9;
    if (len < 3 || len > 106) return -22;
    if (address[1] != 1) return -47;
    char path[105];
    memcpy(path, address+2, len-2);
    path[len-2] = 0;
    if (!*path) return -2;
    if (luna_streq(path, "/var/run/mDNSResponder")) return ios_connect_dnssd(ios_fds[slot]-1);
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


extern void *arm_exec_a64_image_pointer(uint64_t address, size_t size, unsigned prot);

static int ios_errno(int e)
{
    switch (e) {
    case EAGAIN: return 35;
    case EINPROGRESS: return 36;
    case EALREADY: return 37;
    case ENOTSOCK: return 38;
    case EDESTADDRREQ: return 39;
    case EMSGSIZE: return 40;
    case EPROTOTYPE: return 41;
    case ENOPROTOOPT: return 42;
    case EPROTONOSUPPORT: return 43;
    case EAFNOSUPPORT: return 47;
    case EADDRINUSE: return 48;
    case EADDRNOTAVAIL: return 49;
    case ENETDOWN: return 50;
    case ENETUNREACH: return 51;
    case ECONNABORTED: return 53;
    case ECONNRESET: return 54;
    case ENOBUFS: return 55;
    case EISCONN: return 56;
    case ENOTCONN: return 57;
    case ETIMEDOUT: return 60;
    case ECONNREFUSED: return 61;
    case ELOOP: return 62;
    case ENAMETOOLONG: return 63;
    case EHOSTDOWN: return 64;
    case EHOSTUNREACH: return 65;
    case ENOTEMPTY: return 66;
    case EOPNOTSUPP: return 102;
    case ENOSYS: return 78;
    default: return e;
    }
}

#ifdef __linux__
/* ---- Internet sockets and name resolution ----------------------------------------------------------------------
 * The guest's BSD sockets are the host's, with Darwin's numbering translated: errno values, sockaddr layout,
 * option names, message flags. Names are resolved by a host thread that speaks mDNSResponder's client protocol
 * on the unix socket libinfo connects to. */
/* A descriptor argument is an int: only the low 32 bits of the register count. */
static int ios_host_fd(uint64_t slot)
{
    slot = (uint32_t)slot;
    return slot < ios_nofile_default && ios_fds[slot] ? ios_fds[slot]-1 : -1;
}

static int ios_sockaddr_host(const uint8_t *g, size_t len, struct sockaddr_storage *h, socklen_t *hl)
{
    memset(h, 0, sizeof *h);
    if (len < 2) return -22;
    if (g[1] == 2) {
        struct sockaddr_in *a = (struct sockaddr_in *)h;
        if (len < 8) return -22;
        a->sin_family = AF_INET;
        memcpy(&a->sin_port, g+2, 2);
        memcpy(&a->sin_addr, g+4, 4);
        *hl = sizeof *a;
        return 0;
    }
    if (g[1] == 30) {
        struct sockaddr_in6 *a = (struct sockaddr_in6 *)h;
        if (len < 24) return -22;
        a->sin6_family = AF_INET6;
        memcpy(&a->sin6_port, g+2, 2);
        memcpy(&a->sin6_flowinfo, g+4, 4);
        memcpy(&a->sin6_addr, g+8, 16);
        if (len >= 28) memcpy(&a->sin6_scope_id, g+24, 4);
        *hl = sizeof *a;
        return 0;
    }
    return -47;
}

/* The host address in Darwin's layout; returns its length. */
static uint32_t ios_sockaddr_guest(const struct sockaddr *h, uint8_t out[28])
{
    memset(out, 0, 28);
    if (h->sa_family == AF_INET) {
        const struct sockaddr_in *a = (const struct sockaddr_in *)h;
        out[0] = 16; out[1] = 2;
        memcpy(out+2, &a->sin_port, 2);
        memcpy(out+4, &a->sin_addr, 4);
        return 16;
    }
    if (h->sa_family == AF_INET6) {
        const struct sockaddr_in6 *a = (const struct sockaddr_in6 *)h;
        out[0] = 28; out[1] = 30;
        memcpy(out+2, &a->sin6_port, 2);
        memcpy(out+4, &a->sin6_flowinfo, 4);
        memcpy(out+8, &a->sin6_addr, 16);
        memcpy(out+24, &a->sin6_scope_id, 4);
        return 28;
    }
    return 0;
}

/* Copy an address out through (address, length*) the way getsockname and accept do. */
static int ios_return_address(uint64_t at, uint64_t length_at, const struct sockaddr *h)
{
    if (!at || !length_at) return 0;
    uint32_t *length = arm_exec_a64_image_pointer(length_at, 4, 2);
    uint8_t g[28];
    uint32_t n = ios_sockaddr_guest(h, g);
    if (!length) return -14;
    uint32_t room = *length < n ? *length : n;
    void *out = room ? arm_exec_a64_image_pointer(at, room, 2) : NULL;
    if (room && !out) return -14;
    if (room) memcpy(out, g, room);
    *length = n;
    return 0;
}

/* The kernel-control socket "com.apple.netsrc" (PF_SYSTEM/SYSPROTO_CONTROL): the resolver asks it which
 * source address the system would use towards a destination. Requests are {version, interface scope,
 * sockaddr[28]} and replies {sockaddr[28], six 16-bit flags}. The guest end is one side of a datagram
 * socketpair; a request sent to it is answered on the other side by the host's own route selection. */
#define IOS_NETSRC_CTL_ID 1
static int ios_netsrc_peer[ios_nofile_default]; /* host fd + 1 of the answering side */

static int ios_netsrc_socket(uint32_t type, int protocol)
{
    if (type != 2 || protocol != 2) return -43;
    int pair[2];
    if (socketpair(AF_UNIX, SOCK_DGRAM | SOCK_CLOEXEC, 0, pair)) return -ios_errno(errno);
    int slot = ios_install_fd(pair[0], 0);
    if (slot < 0) { close(pair[0]); close(pair[1]); return slot; }
    ios_netsrc_peer[slot] = pair[1] + 1;
    return slot;
}

static void ios_netsrc_close(unsigned slot)
{
    if (ios_netsrc_peer[slot]) close(ios_netsrc_peer[slot]-1);
    ios_netsrc_peer[slot] = 0;
}

static int64_t ios_netsrc_request(unsigned slot, const uint8_t *request, size_t length)
{
    if (length != 36 || read_le32(request) != 1) return -22;
    struct sockaddr_storage destination, source;
    socklen_t destination_len, source_len = sizeof source;
    if (ios_sockaddr_host(request+8, request[8], &destination, &destination_len)) return -22;
    int probe = socket(destination.ss_family, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    uint8_t reply[40] = {0};
    if (probe < 0) return -ios_errno(errno);
    if (connect(probe, (struct sockaddr *)&destination, destination_len) ||
        getsockname(probe, (struct sockaddr *)&source, &source_len)) {
        int error = -ios_errno(errno);
        close(probe);
        return error;
    }
    close(probe);
    ios_sockaddr_guest((struct sockaddr *)&source, reply);
    if (getenv("LUNARIA_TRACE_NET")) {
        char text[64] = "?";
        if (reply[1] == 2) inet_ntop(AF_INET, reply+4, text, sizeof text);
        else inet_ntop(AF_INET6, reply+8, text, sizeof text);
        fprintf(stderr, "[net] netsrc family %u -> source %s\n", request[9], text);
    }
    return write(ios_netsrc_peer[slot]-1, reply, sizeof reply) == sizeof reply ? (int64_t)length : -5;
}

static int ios_inet_socket(uint32_t domain, uint32_t type, int protocol)
{
    if (type != 1 && type != 2) return -43;
    int fd = socket(domain == 2 ? AF_INET : AF_INET6, type | SOCK_CLOEXEC, protocol);
    return fd >= 0 ? ios_install_fd(fd, 0) : -ios_errno(errno);
}

/* LP64 Darwin sa_endpoints embeds pointers, not sockaddr records. */
static int ios_inet_endpoint64(uint64_t addr, uint32_t size,
                               struct sockaddr_storage *host, socklen_t *len)
{
    if (size < 2 || size > 255) return -22;
    const uint8_t *guest = arm_exec_a64_image_pointer(addr, size, 1);
    return guest ? ios_sockaddr_host(guest, size, host, len) : -14;
}

static int ios_connectx64(const uint64_t *r)
{
    int fd = ios_host_fd(r[0]), type;
    socklen_t type_len = sizeof type;
    if (fd < 0) return -9;
    if (getsockopt(fd, SOL_SOCKET, SO_TYPE, &type, &type_len)) return -ios_errno(errno);
    if (!r[1]) return -22;
    const uint8_t *ep = arm_exec_a64_image_pointer(r[1], 40, 1);
    if (!ep) return -14;
    if (!read_le64(ep+24)) return -22;
    if (read_le32(ep) > 1) return -6; /* en0 is the sole emulated interface */
    if (r[3]) return -45; /* deferred connects and TCP Fast Open */
    struct sockaddr_storage dst, src;
    socklen_t dstlen, srclen;
    int error = ios_inet_endpoint64(read_le64(ep+24), read_le32(ep+32), &dst, &dstlen);
    if (!error && read_le64(ep+8))
        error = ios_inet_endpoint64(read_le64(ep+8), read_le32(ep+16), &src, &srclen);
    if (error) return error;
    unsigned count = r[4] ? (uint32_t)r[5] : 0;
    if (r[4] && (!count || count > 1024 || !r[6])) return -22;
    struct iovec vec[count ? count : 1];
    uint64_t total = 0;
    if (count) {
        const uint8_t *iov = arm_exec_a64_image_pointer(r[4], count*16, 1);
        if (!iov) return -14;
        for (unsigned i = 0; i < count; i++, iov += 16) {
            uint64_t size = read_le64(iov+8);
            if (size > INT64_MAX-total) return -22;
            total += size;
            vec[i].iov_base = size ? arm_exec_a64_image_pointer(read_le64(iov), size, 1) : NULL;
            if (size && !vec[i].iov_base) return -14;
            vec[i].iov_len = size;
        }
    }
    if (read_le64(ep+8) && bind(fd, (struct sockaddr *)&src, srclen)) error = -ios_errno(errno);
    if (!error && connect(fd, (struct sockaddr *)&dst, dstlen)) error = -ios_errno(errno);
    uint64_t written = 0;
    if (!error && count) {
        struct msghdr message = {.msg_iov = vec, .msg_iovlen = count};
        ssize_t n = sendmsg(fd, &message, MSG_NOSIGNAL);
        if (n >= 0) written = n;
        else if (errno == EAGAIN) error = type == SOCK_DGRAM ? 0 : -36;
        else error = -ios_errno(errno);
    }
    uint32_t cid = !error || error == -36;
    if (r[6]) {
        void *out = arm_exec_a64_image_pointer(r[6], sizeof written, 2);
        if (out) memcpy(out, &written, sizeof written);
        else if (!error) error = -14;
    }
    if (r[7]) {
        void *out = arm_exec_a64_image_pointer(r[7], sizeof cid, 2);
        if (out) memcpy(out, &cid, sizeof cid);
        else if (!error) error = -14;
    }
    return error;
}

static int ios_msg_flags(int f)
{
    int out = MSG_NOSIGNAL; /* SO_NOSIGPIPE: a closed peer is an error, not a signal */
    if (f & 1) out |= MSG_OOB;
    if (f & 2) out |= MSG_PEEK;
    if (f & 4) out |= MSG_DONTROUTE;
    if (f & 0x40) out |= MSG_WAITALL;
    if (f & 0x80) out |= MSG_DONTWAIT;
    return out;
}

/* Darwin option names to Linux ones. 0 for options that are accepted and ignored, -1 for unknown ones. */
static int ios_sockopt(int level, int name, int *hl, int *hn)
{
    if (level == 0xffff) {
        *hl = SOL_SOCKET;
        switch (name) {
        case 2: *hn = SO_ACCEPTCONN; return 1;
        case 4: *hn = SO_REUSEADDR; return 1;
        case 8: *hn = SO_KEEPALIVE; return 1;
        case 0x20: *hn = SO_BROADCAST; return 1;
        case 0x80: *hn = SO_LINGER; return 1;
        case 0x100: *hn = SO_OOBINLINE; return 1;
        case 0x200: *hn = SO_REUSEPORT; return 1;
        case 0x1001: *hn = SO_SNDBUF; return 1;
        case 0x1002: *hn = SO_RCVBUF; return 1;
        case 0x1005: *hn = SO_SNDTIMEO; return 1;
        case 0x1006: *hn = SO_RCVTIMEO; return 1;
        case 0x1007: *hn = SO_ERROR; return 1;
        case 0x1008: *hn = SO_TYPE; return 1;
        case 0x1022: return 0; /* SO_NOSIGPIPE */
        }
        return -1;
    }
    if (level == 6) {
        *hl = IPPROTO_TCP;
        if (name == 1) { *hn = TCP_NODELAY; return 1; }
        if (name == 0x10) { *hn = TCP_KEEPIDLE; return 1; }
        if (name == 2) { *hn = TCP_MAXSEG; return 1; }
        return -1;
    }
    if (level == 0) {
        *hl = IPPROTO_IP;
        if (name == 3) { *hn = IP_TOS; return 1; }
        if (name == 4) { *hn = IP_TTL; return 1; }
        return 0;
    }
    if (level == 41) {
        *hl = IPPROTO_IPV6;
        if (name == 27) { *hn = IPV6_V6ONLY; return 1; }
        return 0;
    }
    return -1;
}

static int ios_net_setsockopt(uint64_t slot, int level, int name, uint64_t value, uint64_t size)
{
    int fd = ios_host_fd(slot), hl, hn;
    if (fd < 0) return -9;
    int known = ios_sockopt(level, name, &hl, &hn);
    if (known < 0) return -42;
    if (!known) return 0;
    if (size > 64) return -22;
    uint8_t in[64] = {0};
    const void *src = size ? arm_exec_a64_image_pointer(value, size, 1) : NULL;
    if (size && !src) return -14;
    if (size) memcpy(in, src, size);
    if (hn == SO_RCVTIMEO || hn == SO_SNDTIMEO) { /* Darwin timeval: 64-bit seconds, 32-bit microseconds */
        if (size < 12) return -22;
        struct timeval tv = {.tv_sec = (time_t)read_le64(in), .tv_usec = (suseconds_t)read_le32(in+8)};
        return setsockopt(fd, hl, hn, &tv, sizeof tv) ? -ios_errno(errno) : 0;
    }
    return setsockopt(fd, hl, hn, in, (socklen_t)size) ? -ios_errno(errno) : 0;
}

static int ios_net_getsockopt(uint64_t slot, int level, int name, uint64_t value, uint64_t size_at)
{
    int fd = ios_host_fd(slot), hl, hn;
    if (fd < 0) return -9;
    int known = ios_sockopt(level, name, &hl, &hn);
    if (known < 0) return -42;
    uint32_t *size = arm_exec_a64_image_pointer(size_at, 4, 2);
    if (!size) return -14;
    uint8_t out[64] = {0};
    socklen_t n = sizeof out;
    if (!known) { memset(out, 0, 4); n = 4; }
    else if (hn == SO_RCVTIMEO || hn == SO_SNDTIMEO) {
        struct timeval tv; socklen_t tn = sizeof tv;
        if (getsockopt(fd, hl, hn, &tv, &tn)) return -ios_errno(errno);
        uint64_t sec = (uint64_t)tv.tv_sec; uint32_t usec = (uint32_t)tv.tv_usec;
        memcpy(out, &sec, 8); memcpy(out+8, &usec, 4);
        n = 16;
    } else if (getsockopt(fd, hl, hn, out, &n)) return -ios_errno(errno);
    if (known && hn == SO_ERROR && n >= 4) { int e = (int)read_le32(out); e = ios_errno(e); memcpy(out, &e, 4); }
    uint32_t room = *size < n ? *size : n;
    void *dst = room ? arm_exec_a64_image_pointer(value, room, 2) : NULL;
    if (room && !dst) return -14;
    if (room) memcpy(dst, out, room);
    *size = room;
    return 0;
}

/* sendto / recvfrom / sendmsg / recvmsg over the host socket. */
static int64_t ios_net_transfer(uint64_t regs[32], int sending, int message)
{
    int fd = ios_host_fd(regs[0]);
    if (fd < 0) return -9;
    struct sockaddr_storage peer;
    socklen_t peer_len = 0;
    int flags = ios_msg_flags((int)regs[message ? 2 : 3]);
    if (message) {
        const uint8_t *mh = arm_exec_a64_image_pointer(regs[1], 48, 1);
        if (!mh) return -14;
        uint64_t name = read_le64(mh), iov = read_le64(mh+16), control = read_le64(mh+32);
        uint32_t name_len = read_le32(mh+8), count = read_le32(mh+24), control_len = read_le32(mh+40);
        if (count > 16 || control_len > 256) return -22;
        /* Rights sent with the message: Darwin's cmsghdr (32-bit length) rebuilt as Linux's, guest descriptors
         * replaced by the host's. */
        uint8_t host_control[512] __attribute__((aligned(8)));
        size_t host_control_len = 0;
        if (control && control_len) {
            if (!sending) return -22;
            const uint8_t *c = arm_exec_a64_image_pointer(control, control_len, 1);
            if (!c) return -14;
            for (uint32_t at = 0; at + 12 <= control_len; ) {
                uint32_t clen = read_le32(c+at);
                int level = (int)read_le32(c+at+4), type = (int)read_le32(c+at+8);
                if (clen < 12 || at + clen > control_len || level != 0xffff || type != 1) return -22;
                uint32_t nfd = (clen - 12) / 4;
                if (host_control_len + CMSG_SPACE(nfd*4) > sizeof host_control) return -22;
                struct cmsghdr *h = (struct cmsghdr *)(host_control + host_control_len);
                h->cmsg_len = CMSG_LEN(nfd*4); h->cmsg_level = SOL_SOCKET; h->cmsg_type = SCM_RIGHTS;
                for (uint32_t k = 0; k < nfd; k++) {
                    int guest_fd = (int)read_le32(c+at+12+4*k), hf = guest_fd >= 0 ? ios_host_fd((uint64_t)guest_fd) : -1;
                    if (hf < 0) return -9;
                    memcpy(CMSG_DATA(h) + 4*k, &hf, 4);
                }
                host_control_len += CMSG_SPACE(nfd*4);
                at += (clen + 3) & ~3u;
            }
        }
        struct iovec vec[16];
        for (uint32_t i = 0; i < count; i++) {
            const uint8_t *v = arm_exec_a64_image_pointer(iov+16*i, 16, 1);
            if (!v) return -14;
            uint64_t len = read_le64(v+8);
            vec[i].iov_base = len ? arm_exec_a64_image_pointer(read_le64(v), len, sending ? 1 : 2) : NULL;
            vec[i].iov_len = len;
            if (len && !vec[i].iov_base) return -14;
        }
        struct msghdr h = {.msg_iov = vec, .msg_iovlen = count, .msg_control = host_control_len ? host_control : NULL,
                           .msg_controllen = host_control_len};
        if (sending && name && name_len) {
            const uint8_t *a = arm_exec_a64_image_pointer(name, name_len, 1);
            int r = a ? ios_sockaddr_host(a, name_len, &peer, &peer_len) : -14;
            if (r) return r;
            h.msg_name = &peer; h.msg_namelen = peer_len;
        } else if (!sending && name && name_len) { h.msg_name = &peer; h.msg_namelen = sizeof peer; }
        ssize_t n = sending ? sendmsg(fd, &h, flags) : recvmsg(fd, &h, flags);
        if (n < 0) return -ios_errno(errno);
        if (!sending && h.msg_name && h.msg_namelen) {
            uint8_t g[28]; uint32_t gn = ios_sockaddr_guest((struct sockaddr *)&peer, g);
            void *dst = arm_exec_a64_image_pointer(name, name_len < gn ? name_len : gn, 2);
            if (dst) memcpy(dst, g, name_len < gn ? name_len : gn);
            uint32_t reported = gn;
            memcpy((uint8_t *)arm_exec_a64_image_pointer(regs[1]+8, 4, 2), &reported, 4);
        }
        return n;
    }
    uint64_t len = regs[2];
    void *buf = len ? arm_exec_a64_image_pointer(regs[1], len, sending ? 1 : 2) : NULL;
    if (len && !buf) return -14;
    ssize_t n;
    if (sending) {
        if (regs[4] && regs[5]) {
            const uint8_t *a = arm_exec_a64_image_pointer(regs[4], regs[5], 1);
            int r = a ? ios_sockaddr_host(a, regs[5], &peer, &peer_len) : -14;
            if (r) return r;
            n = sendto(fd, buf, len, flags, (struct sockaddr *)&peer, peer_len);
        } else n = send(fd, buf, len, flags);
    } else if (regs[4] && regs[5]) {
        peer_len = sizeof peer;
        n = recvfrom(fd, buf, len, flags, (struct sockaddr *)&peer, &peer_len);
        if (n >= 0) { int r = ios_return_address(regs[4], regs[5], (struct sockaddr *)&peer); if (r) return r; }
    } else n = recv(fd, buf, len, flags);
    return n < 0 ? -ios_errno(errno) : n;
}

/* poll(2) and select(2) over guest descriptors. The emulated device runs its threads on one host thread, so a wait
 * never blocks for long: after a short look the call is interrupted, and the guest's own retry loop asks again. */
static int64_t ios_net_poll(uint64_t fds_at, uint32_t count, int timeout_ms)
{
    if (count > 256) return -22;
    struct pollfd host[256];
    uint8_t *guest = count ? arm_exec_a64_image_pointer(fds_at, (size_t)count*8, 2) : NULL;
    if (count && !guest) return -14;
    for (uint32_t i = 0; i < count; i++) {
        int32_t slot = (int32_t)read_le32(guest+8*i);
        host[i].fd = slot >= 0 ? ios_host_fd((uint64_t)slot) : -1;
        host[i].events = (short)(guest[8*i+4] | guest[8*i+5] << 8);
        host[i].revents = 0;
    }
    int n = poll(host, count, 0);
    if (n == 0 && timeout_ms != 0) {
        n = poll(host, count, 2);
        if (n == 0 && timeout_ms > 0) { /* the guest's own deadline is not tracked here: report expiry after repeated looks */
            static unsigned looks; if (++looks < 64) return -4; looks = 0;
        } else if (n == 0) return -4;
    }
    if (n < 0) return -ios_errno(errno);
    for (uint32_t i = 0; i < count; i++) {
        uint16_t r = (uint16_t)host[i].revents;
        if (host[i].fd < 0 && (int32_t)read_le32(guest+8*i) >= 0) r = 0x20; /* POLLNVAL */
        guest[8*i+6] = r & 255; guest[8*i+7] = r >> 8;
    }
    return n;
}

static int64_t ios_net_select(uint32_t nfds, uint64_t read_at, uint64_t write_at, uint64_t except_at, uint64_t timeout_at)
{
    if (nfds > 1024) return -22;
    uint64_t sets_at[3] = {read_at, write_at, except_at};
    uint8_t *sets[3];
    for (int k = 0; k < 3; k++) {
        sets[k] = sets_at[k] ? arm_exec_a64_image_pointer(sets_at[k], 128, 2) : NULL;
        if (sets_at[k] && !sets[k]) return -14;
    }
    int timeout_ms = -1;
    if (timeout_at) {
        const uint8_t *tv = arm_exec_a64_image_pointer(timeout_at, 12, 1);
        if (!tv) return -14;
        uint64_t sec = read_le64(tv), usec = read_le32(tv+8);
        timeout_ms = sec > 1000000 ? INT_MAX : (int)(sec*1000 + (usec+999)/1000);
    }
    struct pollfd host[1024];
    uint32_t guest_slot[1024], count = 0;
    for (uint32_t fd = 0; fd < nfds; fd++) {
        short events = 0;
        for (int k = 0; k < 3; k++)
            if (sets[k] && (sets[k][fd/8] >> (fd%8) & 1)) events |= k == 0 ? POLLIN : k == 1 ? POLLOUT : POLLPRI;
        if (!events) continue;
        int h = ios_host_fd(fd);
        if (h < 0) return -9;
        host[count] = (struct pollfd){.fd = h, .events = events};
        guest_slot[count++] = fd;
    }
    int n = poll(host, count, 0);
    if (n == 0 && timeout_ms != 0) {
        n = poll(host, count, 2);
        if (n == 0) return -4; /* the guest's retry loop asks again; see ios_net_poll */
    }
    if (n < 0) return -ios_errno(errno);
    int ready = 0;
    for (int k = 0; k < 3; k++) if (sets[k]) memset(sets[k], 0, 128);
    for (uint32_t i = 0; i < count; i++) {
        uint32_t fd = guest_slot[i];
        short r = host[i].revents;
        if (r & (POLLIN | POLLHUP | POLLERR)) if (sets[0] && (host[i].events & POLLIN)) { sets[0][fd/8] |= 1 << (fd%8); ready++; }
        if (r & (POLLOUT | POLLERR)) if (sets[1] && (host[i].events & POLLOUT)) { sets[1][fd/8] |= 1 << (fd%8); ready++; }
        if (r & POLLPRI) if (sets[2]) { sets[2][fd/8] |= 1 << (fd%8); ready++; }
    }
    return ready;
}

/* ---- mDNSResponder: the client protocol of libsystem_dnssd, answered with the host's resolver ---- */
static int ios_read_full(int fd, void *buf, size_t n)
{
    uint8_t *p = buf;
    while (n) {
        ssize_t r = read(fd, p, n);
        if (r <= 0) { if (r < 0 && errno == EINTR) continue; return -1; }
        p += r; n -= (size_t)r;
    }
    return 0;
}

/* Read exactly n bytes, keeping the descriptor sent with any of them (the client passes the one it wants its
 * error code on with the last byte of a request). */
static int ios_read_full_rights(int fd, void *buf, size_t n, int *rights_fd)
{
    uint8_t *p = buf;
    while (n) {
        struct iovec iov = {p, n};
        union { struct cmsghdr align; uint8_t buf[CMSG_SPACE(4*4)]; } control;
        struct msghdr m = {.msg_iov = &iov, .msg_iovlen = 1, .msg_control = control.buf, .msg_controllen = sizeof control.buf};
        ssize_t got = recvmsg(fd, &m, MSG_CMSG_CLOEXEC);
        if (got < 0 && errno == EINTR) continue;
        if (got <= 0) return -1;
        for (struct cmsghdr *c = CMSG_FIRSTHDR(&m); c; c = CMSG_NXTHDR(&m, c))
            if (c->cmsg_level == SOL_SOCKET && c->cmsg_type == SCM_RIGHTS && c->cmsg_len >= CMSG_LEN(4)) {
                if (*rights_fd >= 0) close(*rights_fd);
                memcpy(rights_fd, CMSG_DATA(c), 4);
            }
        p += got; n -= (size_t)got;
    }
    return 0;
}

static int ios_write_full(int fd, const void *buf, size_t n)
{
    const uint8_t *p = buf;
    while (n) {
        ssize_t r = write(fd, p, n);
        if (r <= 0) { if (r < 0 && errno == EINTR) continue; return -1; }
        p += r; n -= (size_t)r;
    }
    return 0;
}

static void ios_dnssd_reply(int fd, const uint32_t context[2], uint32_t op, const uint8_t *body, uint32_t length)
{
    uint8_t out[28+768];
    if (length > 768) return;
    uint32_t h[7] = {htonl(1), htonl(length), 0, htonl(op), context[0], context[1], 0};
    memcpy(out, h, 28);
    memcpy(out+28, body, length);
    ios_write_full(fd, out, 28+length);
}

static void *ios_dnssd_thread(void *arg)
{
    int fd = (int)(intptr_t)arg;
    int trace = getenv("LUNARIA_TRACE_NET") != NULL;
    _Bool shared = 0;
    for (;;) {
        uint32_t h[7];
        int error_fd = -1;
        if (ios_read_full_rights(fd, h, sizeof h, &error_fd)) break;
        uint32_t version = ntohl(h[0]), length = ntohl(h[1]), flags = ntohl(h[2]), op = ntohl(h[3]);
        uint32_t context[2] = {h[4], h[5]};
        if (version != 1 || length > 65536) break;
        uint8_t *data = malloc(length + 1);
        if (!data || ios_read_full_rights(fd, data, length, &error_fd)) { free(data); if (error_fd >= 0) close(error_fd); break; }
        data[length] = 0;
        if (trace) {
            fprintf(stderr, "[net] dnssd op=%u flags=%#x length=%u data:", op, flags, length);
            for (uint32_t q = 0; q < length && q < 64; q++) fprintf(stderr, data[q] >= 32 && data[q] < 127 ? "%c" : "<%02x>", data[q]);
            fputc('\n', stderr);
        }
        if (op == 15) { /* addrinfo_request: flags, interface, protocol, host name */
            /* Without a reply socket of its own the client expects the error code on this one first. */
            uint32_t error = 0;
            /* Only subordinate requests on a shared connection carry an error socket path. */
            size_t skip = shared ? strnlen((const char *)data, length) + 1 : 0;
            if (skip + 13 > length || !memchr(data + skip + 12, 0, length - skip - 12))
                error = htonl((uint32_t)-65540);
            if (error_fd >= 0) { ios_write_full(error_fd, &error, 4); close(error_fd); error_fd = -1; }
            else if (!(flags & 1)) ios_write_full(fd, &error, 4);
            if (!error) {
                uint32_t protocol;
                memcpy(&protocol, data+skip+8, 4);
                protocol = ntohl(protocol);
                const char *name = (const char *)data+skip+12;
                struct addrinfo hint = {.ai_family = AF_UNSPEC, .ai_socktype = SOCK_STREAM}, *list = NULL, *a;
                if (protocol == 1) hint.ai_family = AF_INET;
                else if (protocol == 2) hint.ai_family = AF_INET6;
                int rc = luna_socket_dns(name, NULL, &hint, &list);
                if (trace) {
                    char text[64] = "";
                    if (!rc && list && list->ai_family == AF_INET) inet_ntop(AF_INET, &((struct sockaddr_in *)list->ai_addr)->sin_addr, text, sizeof text);
                    fprintf(stderr, "[net] getaddrinfo %s -> %d %s\n", name, rc, text);
                }
                /* A and AAAA are independent questions. A missing family still
                 * gets a negative answer so a dual-stack client can finish. */
                unsigned wanted = protocol ? protocol & 3u : 3u;
                unsigned found = 0, remaining = 0;
                for (a = rc ? NULL : list; a; a = a->ai_next) {
                    if (a->ai_family != AF_INET && a->ai_family != AF_INET6) continue;
                    found |= a->ai_family == AF_INET ? 1u : 2u;
                    remaining++;
                }
                unsigned missing = wanted & ~found;
                remaining += !!(missing & 1) + !!(missing & 2);
                a = rc ? NULL : list;
                while (remaining) {
                    while (a && a->ai_family != AF_INET && a->ai_family != AF_INET6) a = a->ai_next;
                    int ipv4 = a ? a->ai_family == AF_INET : (missing & 1u) != 0;
                    size_t name_len = strlen(name) + 1;
                    if (name_len > 256) break;
                    uint8_t body[304];
                    uint32_t fields[] = {htonl(2u | (--remaining != 0)), htonl(1),
                                         htonl(a ? 0u : (uint32_t)-65554)};
                    uint16_t rdlen = a ? (ipv4 ? 4 : 16) : 0;
                    uint16_t rr[] = {htons(ipv4 ? 1 : 28), htons(1), htons(rdlen)};
                    memcpy(body, fields, sizeof fields);
                    memcpy(body + sizeof fields, name, name_len);
                    size_t n = sizeof fields + name_len;
                    memcpy(body+n, rr, sizeof rr);
                    n += sizeof rr;
                    if (a) {
                        if (ipv4) memcpy(body+n, &((struct sockaddr_in *)a->ai_addr)->sin_addr, rdlen);
                        else memcpy(body+n, &((struct sockaddr_in6 *)a->ai_addr)->sin6_addr, rdlen);
                        n += rdlen;
                        a = a->ai_next;
                    } else missing &= ~(ipv4 ? 1u : 2u);
                    uint32_t ttl = htonl(rdlen ? 60 : 0);
                    memcpy(body+n, &ttl, sizeof ttl);
                    ios_dnssd_reply(fd, context, 72, body, n + sizeof ttl);
                }
                if (list) freeaddrinfo(list);
            }
        } else if (op == 63 || op == 18) {
            /* cancel and release carry no reply */
        } else if (op == 1) {
            shared = 1;
            uint32_t error = 0; /* a shared connection: the request succeeded, later requests ride on it */
            if (error_fd >= 0) { ios_write_full(error_fd, &error, 4); close(error_fd); error_fd = -1; }
            else if (!(flags & 1)) ios_write_full(fd, &error, 4);
        } else {
            uint32_t error = htonl((uint32_t)-65537); /* kDNSServiceErr_Unknown */
            if (error_fd >= 0) { ios_write_full(error_fd, &error, 4); close(error_fd); error_fd = -1; }
            else if (!(flags & 1)) ios_write_full(fd, &error, 4);
        }
        if (error_fd >= 0) close(error_fd);
        free(data);
    }
    close(fd);
    return NULL;
}

/* The guest connects to /var/run/mDNSResponder: this end of a socket pair is served by a resolver thread. */
static int ios_connect_dnssd(int guest_fd)
{
    if (getenv("LUNARIA_TRACE_NET")) fprintf(stderr, "[net] connect to mDNSResponder on host fd %d\n", guest_fd);
    int pair[2];
    if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, pair)) return -ios_errno(errno);
    if (dup2(pair[0], guest_fd) < 0) { close(pair[0]); close(pair[1]); return -ios_errno(errno); }
    close(pair[0]);
    fcntl(guest_fd, F_SETFD, FD_CLOEXEC);
    pthread_t thread;
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    int rc = pthread_create(&thread, &attr, ios_dnssd_thread, (void *)(intptr_t)pair[1]);
    pthread_attr_destroy(&attr);
    if (rc) { close(pair[1]); return -12; }
    return 0;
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

static plist_t ios_system_version(void)
{
    plist_t doc = NULL;
    int fd = ios_root_open("/System/Library/CoreServices/SystemVersion.plist", O_RDONLY);
    if (fd < 0) return NULL;
    struct stat st;
    if (!fstat(fd, &st) && st.st_size > 0 && st.st_size <= UINT32_MAX) {
        char *bytes = malloc(st.st_size);
        if (bytes && pread(fd, bytes, st.st_size, 0) == st.st_size)
            plist_from_memory(bytes, st.st_size, &doc, NULL);
        free(bytes);
    }
    close(fd);
    return doc;
}

static uint32_t sysctl_copy32(const uint32_t *r,const void *value,size_t size)
{
    uint32_t out=r[2],lenp=r[3];
    if (!lenp || lenp>UINT32_MAX-3) return 14;
    uint32_t len = arm_exec_read32(lenp);
    size_t copied = out && len < size ? len : size;
    uint32_t error = 0;
    if (out && copied && copied - 1 > UINT32_MAX - out) error = 14;
    else {
        if (out) ios_copyout(out, value, copied);
        arm_exec_write32(lenp, copied);
        if (copied < size) error = 12;
    }
    return error;
}
static uint32_t ios_sysctl_kernel(uint32_t *r, uint32_t mib)
{
    uint32_t lenp = r[3];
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
        doc = ios_system_version();
        value = (const uint8_t *)plist_get_string_ptr(plist_dict_get_item(doc, "ProductBuildVersion"), NULL);
        if (!value) { plist_free(doc); return 2; }
        size = strlen((const char *)value) + 1;
    }
    uint32_t error=sysctl_copy32(r,value,size);
    plist_free(doc);
    return error;
}
static uint32_t sysctl32(uint32_t *r)
{
    if (r[1]<2 || r[1]>12) return 22;
    if (!r[0] || r[0]>UINT32_MAX-4*r[1]) return 14;
    uint32_t group=arm_exec_read32(r[0]), key=arm_exec_read32(r[0]+4);
    if (r[4] || r[5]) return 1;
    if (getenv("LUNARIA_TRACE_IOS_CALLS"))
        fprintf(stderr,"[ios] sysctl %u.%u\n",group,key);
    if (group==1 && ((r[1]==2 && (key==35 || key==65)) ||
        (r[1]==4 && key==14 && arm_exec_read32(r[0]+8)==1)))
        return ios_sysctl_kernel(r,key);
    if (group!=6 || r[1]!=2) return 2;
    uint64_t value=0;
    size_t size=4;
    switch (key) {
    case 1: return sysctl_copy32(r,"iPhone5,2",sizeof "iPhone5,2");
    case 2: return sysctl_copy32(r,"N42AP",sizeof "N42AP");
    case 3: case 25: value=2; break;
    case 4: value=1234; break;
    case 5: value=ios_a7_memory_size; break;
    case 7: value=4096; break;
    case 15: value=1300000000; break;
    case 24: value=ios_a7_memory_size; size=8; break;
    default: return 2;
    }
    return sysctl_copy32(r,&value,size);
}
static void mach_sysctl32(uint32_t *r)
{
    uint32_t args[]={r[0],r[1],r[2],r[3],arm_exec_read32(r[13]),arm_exec_read32(r[13]+4)};
    uint32_t error=sysctl32(args);
    if (error) ios_host_set_errno(error);
    r[0]=error ? UINT32_MAX : 0;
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
static uint32_t ios_current_thread_port(uint32_t tid, int acquire_send)
{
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

static int ios_disable_threadsignal(uint32_t tid)
{
    uint32_t name = ios_current_thread_port(tid, 0);
    if (!name) return 12;
    struct ios_port *thread = &ios_ports[(name >> 8)-1];
    thread->signals_disabled = 1;
    thread->cancellation_disabled = 1;
    return 0;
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
static plist_t ios_services, ios_daemon_paths, ios_daemon_ordinals, ios_jobs, ios_job_events;
static int ios_job_credentials(plist_t config)
{
    const char *user = plist_get_string_ptr(plist_dict_get_item(config,"UserName"),NULL);
    const char *group = plist_get_string_ptr(plist_dict_get_item(config,"GroupName"),NULL);
    uint32_t uid = 0, gid = 0;
    if (user) {
        int fd = ios_root_open("/etc/passwd",O_RDONLY);
        FILE *f = fd >= 0 ? fdopen(fd,"r") : NULL;
        if (!f) { if (fd >= 0) close(fd); return -1; }
        struct passwd *pw;
        while ((pw = fgetpwent(f)) && strcmp(pw->pw_name,user)) {}
        if (pw) { uid = pw->pw_uid; gid = pw->pw_gid; }
        fclose(f);
        if (!pw) return -1;
    }
    if (group) {
        int fd = ios_root_open("/etc/group",O_RDONLY);
        FILE *f = fd >= 0 ? fdopen(fd,"r") : NULL;
        if (!f) { if (fd >= 0) close(fd); return -1; }
        struct group *gr;
        while ((gr = fgetgrent(f)) && strcmp(gr->gr_name,group)) {}
        if (gr) gid = gr->gr_gid;
        fclose(f);
        if (!gr) return -1;
    }
    ios_uid = uid;
    ios_gid = gid;
    return 0;
}

static uint32_t *ios_host_service_port(const char *name);

static int ios_load_services(const char *launch_path)
{
    int fd = ios_root_open("/System/Library/LaunchDaemons", O_DIRECTORY | O_RDONLY);
    if (fd < 0) return -1;
    DIR *dir = fdopendir(fd);
    if (!dir) { close(fd); return -1; }
    plist_t index = plist_new_dict();
    int registered = 0;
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
                /* Single-listener jobs with an installed executable can run in
                 * a guest process over the same Mach transport as XPC bundles. */
                plist_t args = plist_dict_get_item(config,"ProgramArguments");
                const char *program = plist_get_string_ptr(plist_dict_get_item(config,"Program"),NULL);
                if (!program) program = plist_get_string_ptr(plist_array_get_item(args,0),NULL);
                if (program && program[0] == '/' && plist_array_get_size(args) <= 1 &&
                    plist_get_node_type(services) == PLIST_DICT && plist_dict_get_size(services) >= 1) {
                    int executable = ios_root_open(program,O_RDONLY);
                    if (executable >= 0) {
                        close(executable);
                        if (!ios_daemon_paths) ios_daemon_paths = plist_new_dict();
                        if (!ios_daemon_ordinals) ios_daemon_ordinals = plist_new_dict();
                    } else program = NULL;
                } else program = NULL;
                const char *label = plist_get_string_ptr(plist_dict_get_item(config,"Label"),NULL);
                if (program && label) {
                    if (!ios_jobs) ios_jobs = plist_new_dict();
                    plist_dict_set_item(ios_jobs,label,plist_new_string(program));
                }
                if (program && launch_path && !strcmp(program,launch_path)) {
                    registered = !ios_job_credentials(config);
                    plist_t events = plist_dict_get_item(config,"LaunchEvents");
                    if (registered && plist_get_node_type(events) == PLIST_DICT)
                        ios_job_events = plist_copy(events);
                }
                if (plist_get_node_type(services) == PLIST_DICT) {
                    plist_dict_iter iter = NULL;
                    plist_dict_new_iter(services, &iter);
                    /* A job's services share one process; the ordinal tells its listeners apart. */
                    unsigned ordinal = 0;
                    for (;;) {
                        char *name = NULL;
                        plist_t value = NULL;
                        plist_dict_next_item(services, iter, &name, &value);
                        if (!name) break;
                        if (program || ios_host_service_port(name)) plist_dict_set_item(index, name, plist_new_uint(0));
                        if (program) {
                            plist_dict_set_item(ios_daemon_paths,name,plist_new_string(program));
                            plist_dict_set_item(ios_daemon_ordinals,name,plist_new_uint(ordinal++));
                        }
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
    return launch_path && !registered ? -1 : 0;
}

/* The process workqueue kqueue owns its event registrations. */
struct ios_knote {
    uint64_t ident, deadline, interval;
    uint8_t event[72];
    uint32_t fflags;
    int active, disabled, deferred_delete, request_vanish, vanished;
    struct ios_knote *next;
};
static struct ios_knote *ios_workq_events;

static void ios_mach_knote_vanish(uint32_t name)
{
    for (struct ios_knote *k = ios_workq_events; k; k = k->next) {
        if (k->ident == name && (int16_t)read_le32(k->event+8) == -8 && k->request_vanish) {
            k->vanished = 1;
            ios_mach_work_pending = 1;
        }
    }
}

static void ios_necp_close(unsigned slot)
{
    if (ios_necp_fd[slot]) {
        struct ios_knote **link = &ios_workq_events;
        while (*link) {
            struct ios_knote *n = *link;
            if (n->ident == slot && (int16_t)read_le32(n->event+8) == -1) {
                *link = n->next;
                free(n);
            } else link = &n->next;
        }
    }
    while (ios_necp_clients[slot]) {
        struct ios_necp_client *client = ios_necp_clients[slot];
        ios_necp_clients[slot] = client->next;
        free(client);
    }
    ios_necp_fd[slot] = 0;
}

static void ios_necp_readiness(unsigned slot)
{
    struct ios_necp_client *c = ios_necp_clients[slot];
    while (c && !c->unread) c = c->next;
    for (struct ios_knote *n = ios_workq_events; n; n = n->next) {
        if (n->ident == slot && (int16_t)read_le32(n->event+8) == -1)
            n->active = c != NULL;
    }
}

static uint64_t ios_clock_ns(clockid_t clock)
{
    struct timespec t;
    clock_gettime(clock, &t);
    return (uint64_t)t.tv_sec * 1000000000 + t.tv_nsec;
}

static uint64_t ios_next_timer = UINT64_MAX;

static uint32_t ios_notify_pid(void)
{
    return getpid() == 2 ? 3 : 2;
}

extern void *arm_exec_a64_image_pointer(uint64_t, size_t, unsigned);

#ifdef __linux__
static int ios_necp_action(const uint64_t *r)
{
    unsigned slot = r[0];
    if (slot >= ios_nofile_default || !ios_necp_fd[slot]) return -9;
    unsigned action = r[1];
    size_t size = r[5];
    if (r[2] && r[3] != 16) return action <= 2 ? -22 : -34;
    uint8_t *id = r[2] ? arm_exec_a64_image_pointer(r[2],16,action == 1 ? 2 : 1) : NULL;
    if (r[2] && !id) return -14;
    int fd = ios_fds[slot]-1;
    uint64_t signal = 1;
    if (action == 1) {
        if (!id || !size || size > 1024 || !r[4]) return -22;
        const void *params = arm_exec_a64_image_pointer(r[4],size,1);
        if (!params) return -14;
        struct ios_necp_client *c = malloc(sizeof *c + size);
        if (!c) return -12;
        if (getentropy(c->id,16)) { free(c); return -5; }
        c->id[6] = (c->id[6] & 15) | 0x40;
        c->id[8] = (c->id[8] & 63) | 0x80;
        memcpy(c->parameters,params,size);
        if (getenv("LUNARIA_TRACE_NET")) {
            fprintf(stderr, "[net] necp client parameters (%zu):", size);
            for (size_t q = 0; q < size && q < 200; q++) fprintf(stderr, " %02x", ((const uint8_t *)params)[q]);
            fputc('\n', stderr);
        }
        c->size = size;
        c->unread = 1;
        if (write(fd,&signal,8) != 8) { free(c); return -5; }
        memcpy(id,c->id,16);
        c->next = ios_necp_clients[slot];
        ios_necp_clients[slot] = c;
        ios_necp_readiness(slot);
        return 0;
    }
    if (action == 2 && !id) return -22;
    if ((action == 3 || action == 4) && (!r[4] || !size)) return -22;
    const uint8_t zero[16] = {0};
    int next_unread = action == 4 && (!id || !memcmp(id,zero,16));
    struct ios_necp_client **link = &ios_necp_clients[slot];
    while (*link && !(next_unread ? (*link)->unread : id && !memcmp(id,(*link)->id,16)))
        link = &(*link)->next;
    struct ios_necp_client *c = *link;
    if (!c) return -2;
    if (action == 2) {
        if (c->unread && read(fd,&signal,8) != 8) return -5;
        *link = c->next;
        free(c);
        ios_necp_readiness(slot);
        return 0;
    }
    /* XNU includes the routed interface's generation and index in addition
     * to the scalar interface index in the network policy result. */
    uint8_t result[] = {
        1,16,0,0,0, 0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,
        2,4,0,0,0, 0,0,0,0,       /* policy result: none */
        5,4,0,0,0, 1,0,0,0,       /* routed interface */
        7,4,0,0,0, 14,0,0,0,      /* direct, IPv4 and IPv6 */
        8,8,0,0,0, 1,0,0,0, 1,0,0,0
    };
    memcpy(result+5,c->id,16);
    size_t length = action == 3 ? c->size : sizeof result;
    if (size < length) return -22;
    void *out = arm_exec_a64_image_pointer(r[4],length,2);
    if (!out) return -14;
    memcpy(out,action == 3 ? c->parameters : result,length);
    if (action == 4 && c->unread) {
        if (read(fd,&signal,8) != 8) return -5;
        c->unread = 0;
        ios_necp_readiness(slot);
    }
    return length;
}
#endif

/* Readiness of a host-backed descriptor for a read or write knote: the note becomes active with the amount of data
 * available (the number of bytes to read, or room to write) and EV_EOF when the peer has gone. */
static void ios_fd_refresh(struct ios_knote *n)
{
    int fd = n->ident < ios_nofile_default && ios_fds[n->ident] ? ios_fds[n->ident]-1 : -1;
    int16_t filter = (int16_t)read_le32(n->event+8);
    struct pollfd p = {.fd = fd, .events = filter == -1 ? POLLIN : POLLOUT};
    n->active = 0;
    if (fd < 0 || poll(&p, 1, 0) <= 0 || !(p.revents & (p.events | POLLHUP | POLLERR))) return;
    int64_t data = 65536;
    if (filter == -1) {
        int available = 0;
        data = ioctl(fd, FIONREAD, &available) == 0 ? available : 0;
    }
    memcpy(n->event+32, &data, 8);
    if (p.revents & POLLHUP) {
        uint32_t word = read_le32(n->event+8) | (0x8000u << 16);
        memcpy(n->event+8, &word, 4);
    }
    n->active = 1;
    static int traced;
    if (traced < 20 && getenv("LUNARIA_TRACE_NET")) {
        traced++;
        fprintf(stderr, "[net] knote ident=%llu filter=%d flags=%#x active data=%lld\n", (unsigned long long)n->ident, filter,
                read_le32(n->event+8) >> 16, (long long)data);
    }
}

static int ios_workq_kevent(const uint64_t *r, uint32_t options, int wide, int *result)
{
    if ((uint32_t)r[0] != UINT32_MAX || (options & ~3u) != 0x20 || !ios_pthread.workqueue_open)
        return -1;
    uint64_t limit = wide ? UINT64_MAX : UINT32_MAX;
    if (r[2] > INT_MAX || r[4] > INT_MAX ||
        r[2]*72 > limit-r[1] || r[4]*72 > limit-r[3]) { *result = -14; return 0; }
    uint8_t *changes = NULL, *events = NULL;
    if (wide) {
        if (r[2]) changes = arm_exec_a64_image_pointer(r[1], r[2]*72, 1);
        if (r[4]) events = arm_exec_a64_image_pointer(r[3], r[4]*72, 2);
        if ((r[2] && !changes) || (r[4] && !events)) { *result = -14; return 0; }
    }
    for (unsigned i = 0; i < r[2]; i++) {
        uint8_t event[72];
        if (wide) memcpy(event, changes+(size_t)i*72, sizeof event);
        else ios_copy_from_guest(event, r[1]+i*72, sizeof event);
        uint64_t ident = read_le64(event);
        uint32_t filter_flags = read_le32(event+8);
        uint32_t flags = filter_flags >> 16, input = read_le32(event+24);
        int16_t filter = (int16_t)filter_flags;
        if (getenv("LUNARIA_TRACE_SVC"))
            fprintf(stderr, "[ios] workq kevent ident=%#llx filter=%d flags=%#x fflags=%#x qos=%#x\n",
                    (unsigned long long)ident, filter, flags, input, read_le32(event+12));
        if ((flags & 0x200) && (flags & 0x181) != 0x181) { *result = -22; return 0; }
        if (filter == -1 || filter == -2) { /* EVFILT_READ, EVFILT_WRITE */
            if (ident >= ios_nofile_default || !ios_fds[ident]) { *result = -9; return 0; }
            if (filter == -2 && ios_necp_fd[ident]) return -1;
        } else if (filter == -4) { /* EVFILT_VNODE: files here are not changed behind the guest's back, so it never fires */
            if (ident >= ios_nofile_default || !ios_fds[ident]) { *result = -9; return 0; }
        } else if (filter == -8) { /* EVFILT_MACHPORT */
            if (ident > UINT32_MAX) { *result = -22; return 0; }
        } else if (filter == -5) { /* EVFILT_PROC: process exit subscription */
            if (input & ~0x80000000u) return -1;
            if (ident != (uint32_t)getpid() && ident != ios_notify_pid() && ident != 1) {
                *result = -3;
                return 0;
            }
        } else if (filter == -6) { /* EVFILT_SIGNAL: no guest signal is ever delivered */
            if (!ident || ident >= 32) { *result = -22; return 0; }
        } else if (filter == -7) { /* EVFILT_TIMER */
            unsigned unit = input & 7;
            if (unit && (unit & (unit-1))) { *result = -22; return 0; }
            flags |= input & 8 ? 0x10 : 0x20;
            uint32_t updated = (flags << 16) | (uint16_t)filter;
            memcpy(event+8, &updated, 4);
        } else if (filter == -14) { /* EVFILT_MEMORYSTATUS */
            if (input & ~0x3fu) { *result = -45; return 0; }
            flags |= 0x20; /* pressure transitions are EV_CLEAR */
            uint32_t updated = (flags << 16) | (uint16_t)filter;
            memcpy(event+8, &updated, 4);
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
            if (filter == -8 && !ios_port_is((uint32_t)ident, IOS_RECEIVE)) { *result = -2; return 0; }
            note = calloc(1, sizeof *note);
            if (!note) { *result = -12; return 0; }
            note->ident = ident;
            note->request_vanish = !!(flags & 0x200);
            *slot = note;
        }
        if (filter == -7 && note->deadline == ios_next_timer) ios_next_timer = 0;
        if (flags & 2) {
            if ((flags & 0x184) == 0x180 && note->disabled) {
                note->deferred_delete = 1;
                *result = -36; /* EINPROGRESS */
                return 0;
            }
            *slot = note->next;
            free(note);
            continue;
        }
        if (flags & 1) {
            /* EV_VANISHED on EV_ADD requests a future notification of revocation. */
            uint32_t stored = read_le32(event+8) & ~(0x200u << 16);
            memcpy(event+8,&stored,4);
            memcpy(note->event, event, sizeof event);
        }
        if (flags & 4) note->disabled = 0;
        if (flags & 8) note->disabled = 1;
        if (filter == -7 && (flags & 1)) {
            uint64_t scale = input & 1 ? 1000000000u : input & 2 ? 1000u : input & 4 ? 1 : 1000000u;
            uint64_t value = read_le64(event+32) * scale;
            uint64_t now = ios_clock_ns(CLOCK_MONOTONIC);
            note->interval = input & 8 ? 0 : value;
            if (input & 8) {
                uint64_t wall = ios_clock_ns(CLOCK_REALTIME);
                value = value > wall ? value-wall : 0;
            }
            note->deadline = value < UINT64_MAX-now ? now+value : UINT64_MAX;
            note->active = 0;
            uint64_t zero = 0;
            memcpy(note->event+32, &zero, 8);
        }
        if (filter == -7 && !note->disabled && note->deadline < ios_next_timer)
            ios_next_timer = note->deadline;
        if (filter == -8 && !note->disabled) ios_mach_work_pending = 1;
        if (filter == -1 && ios_necp_fd[ident]) ios_necp_readiness((unsigned)ident);
        else if (filter == -1 || filter == -2) ios_fd_refresh(note);
        if (filter != -10) continue;
        uint32_t bits = input & 0xffffff;
        switch (input >> 30) {
        case 1: note->fflags &= bits; break;
        case 2: note->fflags |= bits; break;
        case 3: note->fflags = bits; break;
        }
        if (input & 0x01000000) note->active = 1;
    }
    for (struct ios_knote *note = ios_workq_events; note; note = note->next) {
        int16_t kind = (int16_t)read_le32(note->event+8);
        if ((kind == -1 && !ios_necp_fd[note->ident < ios_nofile_default ? note->ident : 0]) || kind == -2)
            if (!note->disabled && note->ident < ios_nofile_default) ios_fd_refresh(note);
    }
    unsigned n = 0;
    struct ios_knote **slot = &ios_workq_events;
    while (*slot && n < r[4] && !(options & 2)) {
        struct ios_knote *note = *slot;
        if (note->active && !note->disabled) {
            if (wide) {
                uint8_t *dst = events+(size_t)n*72;
                memcpy(dst, note->event, 72);
                memcpy(dst+24, &note->fflags, 4);
            } else {
                uint32_t dst = r[3]+72*n;
                ios_copyout(dst, note->event, 72);
                arm_exec_write32(dst+24, note->fflags);
            }
            n++;
            uint32_t flags = read_le32(note->event+8) >> 16;
            if (flags & 0x10) { *slot = note->next; free(note); continue; }
            if (flags & 0x20) note->active = 0;
            if (flags & 0x80) note->disabled = 1; /* EV_DISPATCH */
        }
        slot = &note->next;
    }
    *result = (int)n;
    return 0;
}

static unsigned ios_xpc_domain_routine(const uint8_t *p, size_t len, const char **service, int *process_lookup)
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
            if (luna_streq(key, "subsystem")) subsystem = n;
            else if (luna_streq(key, "routine")) routine = n;
            else if (luna_streq(key, "type")) domain = n;
            else if (luna_streq(key, "handle")) handle = n;
        } else if (type == 0xa000) {
            if (end-p < 20 || (strcmp(key,"instance") && (read_le64(p+4) || read_le64(p+12)))) return 0;
            p += 20;
            continue;
        } else if (type == 0x9000) {
            uint32_t n = read_le32(p+4);
            size_t padded_size = ((uint64_t)n+3) & ~UINT64_C(3);
            if (!n || padded_size > (size_t)(end-p)-8 ||
                memchr(p+8, 0, n) != p+8+n-1) return 0;
            if (service && luna_streq(key, "name")) *service = (const char *)p+8;
            p += 8+padded_size;
            continue;
        } else if (type == 0xf000) {
            uint32_t bytes = read_le32(p+4);
            if (bytes < 4 || bytes > (size_t)(end-p)-8) return 0;
            if (luna_streq(key, "paths")) paths = read_le32(p+8) != 0;
            p += 8 + (size_t)bytes;
            continue;
        } else return 0;
        p += 12;
    }
    if (p == end && subsystem == 4 && routine == 400) return 400;
    if (p == end && subsystem == 2 && routine == 712) return 712;
    if (p == end && subsystem == 2 && routine == 710 && domain == 5 &&
        handle == (uint32_t)getpid() && service && *service) return 710;
    if (p == end && subsystem == 7 && routine == 100 && domain == 7 && !handle) return 100;
    if (p == end && !handle && service && *service &&
        ((subsystem == 3 && domain == 6 && routine == 805) ||
         (subsystem == 5 && domain == 7 && (routine == 206 || routine == 207)) ||
         (subsystem == 3 && (domain == 1 || domain == 7) && routine == 804))) return (unsigned)routine;
    if (p != end || subsystem != 3 || domain != 5 || handle != (uint32_t)getpid())
        return 0;
    if (routine == 804 && service && *service && process_lookup) {
        *process_lookup = 1;
        return 804;
    }
    if ((routine == 800 && paths >= 0) || (routine == 802 && paths >= 0) ||
        (routine == 803 && paths == -1)) return (unsigned)routine;
    return 0;
}

/* The virtual device stays awake while executing guest code. Keep power
 * assertions local to the guest rather than inhibiting the host's sleep. */
static uint32_t ios_power_service;
struct ios_idle_assertion {
    uint32_t id, refs;
    uint64_t release_at;
};
static struct ios_idle_assertion ios_idle_assertions[128];
static uint32_t ios_next_assertion;

static uint32_t ios_backboard_hid_service, ios_audio_service, ios_commcenter_service, ios_containermanager_service, ios_profiled_service;
static plist_t ios_key_commands;
static uint32_t ios_systemapp_service, ios_workspace_service, ios_processinfo_service, ios_workspace_endpoint, ios_hid_service, ios_gestalt_service, ios_preferences_service, ios_notify_service, ios_display_service, ios_statusbar_service, ios_render_service, ios_mapdb_service, ios_usernotify_service, ios_identifier_service, ios_logd_service;
extern int arm_exec_host_egl_init(void);
extern int arm_exec_host_window_close_requested(void);
extern int arm_exec_fb_width(void);
extern int arm_exec_fb_height(void);
extern unsigned long long luna_comp_frames(void);

struct ios_panel_extent { int width, height; };

static struct ios_panel_extent ios_panel_pixels(void)
{
    int w = arm_exec_fb_width(), h = arm_exec_fb_height();
    return (struct ios_panel_extent){w < h ? w : h, w < h ? h : w};
}

static void ios_render_displays(char **bytes, uint32_t *length)
{
    plist_t displays = plist_new_array();
    if (arm_exec_host_egl_init() && !arm_exec_host_window_close_requested()) {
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
    plist_to_bin(displays, bytes, length);
    plist_free(displays);
}

static int ios_render_rpc(uint32_t *r)
{
    uint32_t msg = r[0];
    if (r[1] != 3 || r[2] != 24 || msg > UINT32_MAX-60 ||
        !ios_render_service || arm_exec_read32(msg+8) != ios_render_service ||
        arm_exec_read32(msg+12) != r[4] || !ios_port_is(r[4], IOS_REPLY) ||
        arm_exec_read32(msg+20) != 40225) return -1;
    if (r[3] < 60) { r[0] = 0x10004004; return 0; }
    char *bytes = NULL;
    uint32_t length = 0, address = 0;
    ios_render_displays(&bytes, &length);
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
static unsigned ios_display_reply(uint32_t id, uint32_t port, uint32_t reply[15])
{
    uint32_t size = id == 6001000 ? 40 : 52;
    int alive = arm_exec_host_egl_init() && !arm_exec_host_window_close_requested();
    reply[0] = 18u << 8; reply[1] = size; reply[3] = port;
    reply[5] = id+100; reply[7] = 1;
    if (id == 6001000) reply[9] = alive;
    else if (alive) {
        /* The built-in iPhone panel has portrait-native coordinates.
         * UIKit applies the interface orientation to that fixed display. */
        struct ios_panel_extent panel = ios_panel_pixels();
        float geometry[] = {panel.width, panel.height, 2, 0};
        memcpy(reply+9, geometry, sizeof geometry);
    } else {
        size = 36;
        reply[1] = size;
        reply[8] = 5;
    }
    reply[size/4+1] = 8;
    return size+8;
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
    uint32_t reply[15] = {0};
    size = ios_display_reply(id, r[4], reply)-8;
    for (unsigned i = 0; i < size/4+2; i++)
        arm_exec_write32(msg+4*i, reply[i]);
    r[0] = 0;
    return 0;
}
static const uint8_t *ios_xpc_field(const uint8_t *dict, const char *key);
static plist_t ios_process_services, ios_service_paths;
#ifdef __linux__
struct ios_service_link {
    struct ios_service_link *next;
    int fd;
    pid_t child;
    char *path;
};
static struct ios_service_link *ios_links;
static int ios_service_socket = -1;

/* fd 3 belongs to the service launcher only in a --ios-xpc-service child. */
static struct ios_service_link *ios_start_service(const char *path)
{
    for (struct ios_service_link *l = ios_links; l; l = l->next)
        if (l->path && !strcmp(l->path,path)) return l;
    int pair[2];
    if (socketpair(AF_UNIX,SOCK_SEQPACKET | SOCK_CLOEXEC,0,pair)) return NULL;
    struct ios_service_link *link = calloc(1,sizeof *link);
    posix_spawn_file_actions_t actions;
    if (link && !posix_spawn_file_actions_init(&actions)) {
        char *args[] = {"lunaria","--ios-xpc-service",(char *)path,"--mach-socket",NULL};
        int error = posix_spawn_file_actions_adddup2(&actions,pair[1],3);
        if (!error) error = posix_spawn(&link->child,"/proc/self/exe",&actions,NULL,args,environ);
        posix_spawn_file_actions_destroy(&actions);
        if (!error) {
            close(pair[1]);
            link->path = strdup(path);
            link->fd = pair[0];
            link->next = ios_links;
            ios_links = link;
            return link;
        }
    }
    close(pair[0]);
    close(pair[1]);
    free(link);
    return NULL;
}
#endif
static plist_t ios_service_listeners;

static plist_t ios_read_root_plist(const char *path)
{
    int fd = ios_root_open(path, O_RDONLY);
    if (fd < 0) return NULL;
    struct stat st;
    plist_t plist = NULL;
    if (!fstat(fd,&st) && S_ISREG(st.st_mode) && st.st_size > 0 && st.st_size <= UINT32_MAX) {
        void *data = mmap(NULL,st.st_size,PROT_READ,MAP_PRIVATE,fd,0);
        if (data != MAP_FAILED) {
            plist_from_memory(data,st.st_size,&plist,NULL);
            munmap(data,st.st_size);
        }
    }
    close(fd);
    return plist;
}

/* launchd discovers embedded services alongside registered executable images. */
static void ios_index_image_services(const uint8_t *payload)
{
    const uint8_t *paths = ios_xpc_field(payload+8, "paths");
    if (!paths || read_le32(paths) != 0xf000 || read_le32(paths+4) < 4) return;
    const uint8_t *end = paths + 8 + read_le32(paths+4);
    const uint8_t *p = paths + 12;
    for (uint32_t i = read_le32(paths+8); i; --i) {
        const char *image = (const char *)p;
        const uint8_t *nul = memchr(p, 0, end-p);
        if (!nul) return;
        size_t padded = ((size_t)(nul-p)+4) & ~(size_t)3;
        if (padded > (size_t)(end-p) || end-p-padded < 12 ||
            read_le32(p+padded) != 0x4000) return;
        p += padded+12;
        const char *slash = strrchr(image, '/');
        char path[PATH_MAX];
        if (!slash || slash-image >= (ptrdiff_t)(sizeof path-sizeof "/XPCServices")) continue;
        snprintf(path, sizeof path, "%.*s/XPCServices", (int)(slash-image), image);
        int fd = ios_root_open(path, O_RDONLY | O_DIRECTORY);
        if (fd < 0) continue;
        DIR *dir = fdopendir(fd);
        if (!dir) { close(fd); continue; }
        struct dirent *entry;
        while ((entry = readdir(dir))) {
            size_t n = strlen(entry->d_name);
            if (n <= 4 || strcmp(entry->d_name+n-4, ".xpc")) continue;
            char info[PATH_MAX];
            if (snprintf(info, sizeof info, "%s/%s/Info.plist", path, entry->d_name) >= (int)sizeof info) continue;
            plist_t config = ios_read_root_plist(info);
            const char *name = plist_get_string_ptr(plist_dict_get_item(config,"CFBundleIdentifier"),NULL);
            const char *exe = plist_get_string_ptr(plist_dict_get_item(config,"CFBundleExecutable"),NULL);
            if (name && exe && *exe && !strchr(exe,'/') && plist_get_node_type(plist_dict_get_item(config,"XPCService")) == PLIST_DICT) {
                if (!ios_process_services) ios_process_services = plist_new_dict();
                if (!plist_dict_get_item(ios_process_services,name)) {
                    if (snprintf(info,sizeof info,"%s/%s/%s",path,entry->d_name,exe) >= (int)sizeof info) {
                        plist_free(config);
                        continue;
                    }
                    if (!ios_service_paths) ios_service_paths = plist_new_dict();
                    plist_dict_set_item(ios_service_paths,name,plist_new_string(info));
                    uint8_t multiple = 0;
                    plist_get_bool_val(plist_dict_get_item(plist_dict_get_item(config,"XPCService"),
                                                           "_MultipleInstances"), &multiple);
                    plist_dict_set_item(ios_process_services,name,multiple ? plist_new_dict() : plist_new_uint(0));
                }
            }
            plist_free(config);
        }
        closedir(dir);
    }
}

static uint32_t ios_listener_port(const char *service, int checkin)
{
    uint32_t port = 0;
#ifdef __linux__
    static struct ios_service_link *listener_link;
    if (ios_service_socket >= 0) {
        listener_link = calloc(1,sizeof *listener_link);
        if (!listener_link) return 0;
        listener_link->fd = ios_service_socket;
        listener_link->next = ios_links;
        ios_links = listener_link;
        ios_service_socket = -1;
    }
    uint64_t ordinal = 0;
    plist_get_uint_val(plist_dict_get_item(ios_daemon_ordinals,service),&ordinal);
    if (listener_link) {
        for (uint32_t i = 0; i < ios_port_count; i++)
            if (ios_ports[i].link == listener_link && ios_ports[i].link_name == ordinal &&
                ios_ports[i].kind == IOS_RECEIVE) { port = ((i+1)<<8)|3; break; }
    }
#endif
    if (!port) {
        port = ios_port_acquire(IOS_RECEIVE);
        if (!port) return 0;
        ios_ports[(port>>8)-1].send_refs = 0;
#ifdef __linux__
        if (listener_link) {
            ios_ports[(port>>8)-1].link = listener_link;
            ios_ports[(port>>8)-1].link_name = ordinal;
        }
#endif
    }
    if (checkin) {
        if (!ios_service_listeners) ios_service_listeners = plist_new_dict();
        plist_dict_set_item(ios_service_listeners,service,plist_new_uint(port));
    }
    return port;
}

/* Only advertise a service when the image supplies its executable, a process
 * has checked in, or a host receiver handles messages for the name. */
static uint32_t *ios_host_service_port(const char *name)
{
    static const struct { const char *name; uint32_t *port; } services[] = {
        {"com.apple.frontboard.systemappservices", &ios_systemapp_service},
        {"com.apple.PowerManagement.control", &ios_power_service},
        {"com.apple.frontboard.workspace", &ios_workspace_service},
        {"com.apple.assertiond.processinfoservice", &ios_processinfo_service},
        {"com.apple.backboard.hid.services", &ios_backboard_hid_service},
        {"com.apple.iohideventsystem", &ios_hid_service},
        {"com.apple.mobilegestalt.xpc", &ios_gestalt_service},
        {"com.apple.cfprefsd.daemon", &ios_preferences_service},
        {"com.apple.usernotifications.usernotificationservice", &ios_usernotify_service},
        {"com.apple.lsd.advertisingidentifiers", &ios_identifier_service},
        {"com.apple.lsd.mapdb", &ios_mapdb_service},
        {"com.apple.logd", &ios_logd_service},
        {"com.apple.CARenderServer", &ios_render_service},
        {"com.apple.UIKit.statusbarserver", &ios_statusbar_service},
        {"com.apple.backboard.display.services", &ios_display_service},
        {"com.apple.system.notification_center", &ios_notify_service},
        {"com.apple.audio.AudioSession", &ios_audio_service},
        {"com.apple.commcenter.xpc", &ios_commcenter_service},
        {"com.apple.managedconfiguration.profiled.public", &ios_profiled_service},
        {"com.apple.containermanagerd", &ios_containermanager_service},
    };
    for (size_t i = 0; i < sizeof services / sizeof *services; ++i)
        if (!strcmp(name, services[i].name)) return services[i].port;
    return NULL;
}

static int ios_bootstrap_reply(const uint8_t *payload, size_t length, uint32_t reply_port,
                               unsigned options, uint32_t reply[32])
{
    const char *service = NULL;
    int process_lookup = 0;
    unsigned routine = ios_xpc_domain_routine(payload, length, &service, &process_lookup);
    uint32_t service_port = 0;
    int checkin_error = 0;
    /* Drain the earlier asynchronous image registration before uncorking
     * the domain. Keep the serialized image dictionary for service lookup. */
    while (ios_bootstrap_head) {
        struct ios_bootstrap_message *m = ios_bootstrap_head;
        if (m->id != 0x10000000 || ios_xpc_domain_routine(m->data, m->size, NULL, NULL) != 802)
            return -1;
        ios_index_image_services(m->data);
        ios_bootstrap_head = m->next;
        if (!ios_bootstrap_head) ios_bootstrap_tail = &ios_bootstrap_head;
        ios_bootstrap_count--;
        m->next = ios_domain_images;
        ios_domain_images = m;
    }
    /* launchd resolves the target job before accepting connection bootstrap data.
     * A name absent from the process domain returns XPC_ERROR_NO_SUCH_SERVICE (113). */
    if (routine == 710 && !plist_dict_get_item(ios_process_services,service)) checkin_error = 113;
    if (routine == 805) {
        plist_t config = NULL;
        int matches = 0;
        const char *program = plist_get_string_ptr(plist_dict_get_item(ios_daemon_paths,service),NULL);
        if (program && ios_main_member && !strcmp(ios_main_member,program)) matches = 1;
        else if (ios_main_member && strstr(ios_main_member,"/XPCServices/")) {
            char path[PATH_MAX];
            const char *slash = strrchr(ios_main_member,'/');
            if (snprintf(path,sizeof path,"%.*s/Info.plist",(int)(slash-ios_main_member),ios_main_member)
                    >= (int)sizeof path) return -1;
            config = ios_read_root_plist(path);
            const char *ident = plist_get_string_ptr(plist_dict_get_item(config,"CFBundleIdentifier"),NULL);
            matches = ident && !strcmp(ident,service);
        }
        if (!matches) checkin_error = 1102;
        else if (plist_dict_get_item(ios_service_listeners,service)) checkin_error = 1103;
        else {
            service_port = ios_listener_port(service,1);
            if (!service_port) { plist_free(config); return -1; }
        }
        plist_free(config);
    }
    if (routine == 206 && (ios_services || !ios_load_services(NULL))) {
        plist_t item = plist_dict_get_item(ios_services, service);
        uint64_t previous = 0;
        if (item) plist_get_uint_val(item, &previous);
        const char *program = plist_get_string_ptr(plist_dict_get_item(ios_daemon_paths,service),NULL);
        int own = program && ios_main_member && !strcmp(program,ios_main_member);
        if (own ? plist_dict_get_item(ios_service_listeners,service) != NULL :
            previous && ios_ports[(previous >> 8)-1].kind != IOS_PORT_UNUSED) {
            checkin_error = 1103; /* BOOTSTRAP_SERVICE_ACTIVE */
        } else {
            service_port = own ? ios_listener_port(service,1) : ios_port_acquire(IOS_RECEIVE);
            if (!service_port) return -1;
            if (!own) ios_ports[(service_port >> 8)-1].send_refs = 0;
            plist_dict_set_item(ios_services, service, plist_new_uint(service_port));
        }
    }
    if ((routine == 207 || routine == 804) && (ios_services || !ios_load_services(NULL))) {
        plist_t item = plist_dict_get_item(process_lookup ? ios_process_services : ios_services, service);
        if (process_lookup && plist_get_node_type(item) == PLIST_DICT) {
            char key[33] = "";
            const uint8_t *instance = ios_xpc_field(payload+8,"instance");
            if (instance) {
                if (read_le32(instance) != 0xa000) return -1;
                for (unsigned i=0; i<16; i++) snprintf(key+2*i,3,"%02x",instance[4+i]);
            }
            if (!plist_dict_get_item(item,key)) plist_dict_set_item(item,key,plist_new_uint(0));
            item = plist_dict_get_item(item,key);
        }
        uint32_t *host_port = process_lookup ? NULL : ios_host_service_port(service);
        const char *program = plist_get_string_ptr(plist_dict_get_item(
            process_lookup ? ios_service_paths : ios_daemon_paths, service), NULL);
        int guest_mapdb = program && host_port == &ios_mapdb_service;
        if (item) {
            uint64_t port = 0;
            plist_get_uint_val(item, &port);
            if (!port) {
                if (program && !process_lookup && ios_main_member && !strcmp(program,ios_main_member)) {
                    port = ios_listener_port(service,0);
                    if (port) ios_ports[(port >> 8)-1].send_refs++;
                } else port = ios_port_acquire(IOS_SERVICE);
                plist_set_uint_val(item, port);
            } else if (ios_ports[(port >> 8)-1].send_refs < 65535) {
                ios_ports[(port >> 8)-1].send_refs++;
            }
            service_port = port;
            /* Services answered by the host stay in-process: no guest daemon is started for them. */
            if (port && ios_port_is(port,IOS_SERVICE) && (!host_port || guest_mapdb))
                ios_ports[(port>>8)-1].service_executable = program;
            if (port && !process_lookup && ios_ports[(port>>8)-1].service_executable) {
                uint64_t ordinal = 0;
                plist_get_uint_val(plist_dict_get_item(ios_daemon_ordinals,service),&ordinal);
                ios_ports[(port>>8)-1].link_name = ordinal;
            }
            if (host_port && port) {
                *host_port = port;
                ios_ports[(port>>8)-1].host_receiver = !guest_mapdb;
            }
        }
    }
    if ((routine == 207 || routine == 804) && getenv("LUNARIA_TRACE_SVC"))
        fprintf(stderr, "[ios] bootstrap lookup %s port=%#x\n", service, service_port);
    /* launchd answers a lookup of an unregistered name with BOOTSTRAP_UNKNOWN_SERVICE. */
    if (!checkin_error && !service_port && (routine == 207 || routine == 804)) checkin_error = 1102;
    if (routine == 400) {
        const uint8_t *stream = ios_xpc_field(payload+8,"stream");
        const uint8_t *flags = ios_xpc_field(payload+8,"flags");
        if (!stream || read_le32(stream) != 0x9000 || !service || !flags ||
            read_le32(flags) != 0x4000 || read_le64(flags+4)) return -1;
        const char *key = (const char *)stream+8;
        const uint8_t *descriptor = ios_xpc_field(payload+8,"descriptor");
        plist_t events = plist_dict_get_item(ios_job_events,key);
        if (descriptor) {
            if (read_le32(descriptor) != 0xf000) return -1;
            if (!ios_job_events) ios_job_events = plist_new_dict();
            if (!events) {
                events = plist_new_dict();
                plist_dict_set_item(ios_job_events,key,events);
            }
            plist_dict_set_item(events,service,plist_new_data((const char *)descriptor,
                                (uint64_t)read_le32(descriptor+4)+8));
        } else if (plist_dict_get_item(events,service)) plist_dict_remove_item(events,service);
    } else if (!checkin_error && !service_port && routine != 800 && routine != 803) return -1;
    if (routine == 800) {
        struct ios_bootstrap_message *m = malloc(sizeof *m + length);
        if (!m) return -1;
        m->id = 0x10000000;
        ios_index_image_services(payload);
        m->size = length;
        m->voucher = 0;
        memcpy(m->data, payload, length);
        m->next = ios_domain_images;
        ios_domain_images = m;
    }
    if (routine == 803 && !ios_domain_active) {
        if (!ios_domain_images) return -1;
        ios_domain_active = 1;
    }
    uint32_t empty[] = {18u << 8, 44, 0, reply_port, 0, 0x20000000,
                        0x58504321, 5, 0xf000, 4, 0};
    memcpy(reply, empty, sizeof empty);
    if (service_port) {
        /* One received send-right descriptor, referenced by the XPC port value. */
        uint32_t message[] = {0x80001200, 0, 0, reply_port, 0, 0x20000000,
            1, service_port, 0, 17u << 16, 0x58504321, 5, 0xf000,
            16, 1, 0x74726f70, 0, 0xd000};
        if (routine == 206 || routine == 805) {
            message[9] = 16u << 16; /* MACH_MSG_TYPE_PORT_RECEIVE */
            message[17] = 0x15000;  /* XPC_TYPE_MACH_RECV */
        }
        message[1] = sizeof message;
        memcpy(reply, message, sizeof message);
    }
    if (checkin_error) {
        uint32_t error[] = {18u<<8, 64, 0, reply_port, 0, 0x20000000,
                            0x58504321, 5, 0xf000, 24, 1, 0x6f727265, 0x72,
                            0x3000, (uint32_t)checkin_error, 0};
        memcpy(reply, error, sizeof error);
    }
    unsigned reply_size = reply[1];
    unsigned trailer = ((options >> 24) & 15) == 3 ? 52 : 8;
    memset((uint8_t *)reply + reply_size, 0, trailer);
    reply[reply_size/4 + 1] = trailer;
    if (trailer == 52) reply[reply_size/4 + 10] = 1; /* launchd audit token PID */
    return reply_size + trailer;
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
    uint32_t reply[32];
    int bytes = ios_bootstrap_reply(payload, size-24, r[4], r[1], reply);
    free(payload);
    if (bytes < 0) return -1;
    if (r[3] < (unsigned)bytes || msg > UINT32_MAX-(unsigned)bytes) {
        r[0] = 0x10004004;
        return 0;
    }
    ios_copyout(msg, (const uint8_t *)reply, bytes);
    r[0] = 0;
    return 0;
}

/* One-way service messages carry the transferred rights until dequeued.
 * Port objects use stable indices even after their last local uref moves. */
static int ios_service_destination(uint32_t name)
{
    uint32_t index = name >> 8;
    if ((name & 255) != 3 || !index || index > ios_port_count) return 0;
    const struct ios_port *port = &ios_ports[index-1];
    return port->send_refs && (port->kind == IOS_SERVICE ||
                               (port->kind == IOS_RECEIVE && port->receive_transferred));
}

static int ios_send_possible(uint32_t name)
{
    struct ios_port *p = &ios_ports[(name >> 8)-1];
    uint32_t notify = p->send_possible_notify;
    if (!notify || !p->send_possible_armed || p->queued >= p->queue_limit) return 0;
    if (ios_port_is(notify, IOS_RECEIVE) || ios_port_is(notify, IOS_REPLY)) {
        uint32_t words[] = {18u<<8, 36, 0, notify, 0, 66, 0, 1, name};
        struct ios_queued_message *m = malloc(sizeof *m + sizeof words);
        if (!m) return -1;
        m->next = NULL;
        m->size = sizeof words;
        m->sender_pid = (uint32_t)getpid();
        m->sender_uid = ios_uid;
        m->sender_gid = ios_gid;
        m->local_rights = 0;
        m->received_right = 0;
        memcpy(m->bytes, words, sizeof words);
        struct ios_port *dest = &ios_ports[(notify >> 8)-1];
        if (dest->last) dest->last->next = m;
        else dest->first = m;
        dest->last = m;
        dest->queued++;
        ios_wake_receivers(notify);
    }
    p->send_possible_notify = 0;
    p->send_possible_armed = 0;
    return 0;
}

static int ios_service_send(uint32_t *r, const uint8_t *wide_message)
{
    uint32_t addr = r[0], size = r[2];
    if ((r[1] & ~0x400b0u) != 1 || size < 24 || (!wide_message && addr > UINT32_MAX-size)) return -1;
    uint8_t header[28];
    if (!wide_message) ios_copy_from_guest(header, addr, size < 28 ? size : 28);
    const uint8_t *msg = wide_message ? wide_message : header;
    uint32_t dest = read_le32(msg+8), bits = read_le32(msg);
    uint32_t voucher = read_le32(msg+16);
    unsigned voucher_right = (bits >> 16) & 255;
    int local = wide_message && ios_port_is(dest, IOS_RECEIVE) && ios_ports[(dest>>8)-1].send_refs;
    if ((!local && !ios_service_destination(dest)) || (bits & ~0x80ff0000u) != 19 || read_le32(msg+12) ||
        (voucher ? (!ios_is_voucher(voucher) || (voucher_right != 17 && voucher_right != 19)) :
                   voucher_right != 0)) return -1;
    struct ios_port *service = &ios_ports[(dest >> 8)-1];
    if (service->queued >= service->queue_limit) {
        if ((r[1] & 0x80) && service->send_possible_notify) service->send_possible_armed = 1;
        if (!(r[1] & 0x10) || r[5]) return -1;
        r[0] = 0x10000004; /* MACH_SEND_TIMED_OUT */
        return 0;
    }
    uint32_t count = 0;
    if (bits >> 31) {
        if (size < 28) return -1;
        count = read_le32(msg+24);
        if (count > (size-28)/12) return -1;
    }
    struct ios_queued_message *m = malloc(sizeof *m + (size_t)size);
    if (!m) { r[0] = 0x1000000d; return 0; }
    m->sender_pid = (uint32_t)getpid();
    m->sender_uid = ios_uid;
    m->sender_gid = ios_gid;
    m->local_rights = 0;
    m->received_right = 0;
    m->size = size;
    m->next = NULL;
    if (wide_message) memcpy(m->bytes, wide_message, size);
    else ios_copy_from_guest(m->bytes, addr, size);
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
        if (getenv("LUNARIA_TRACE_SVC")) {
            const uint8_t *d = m->bytes+28+12*i; uint32_t n = read_le32(d);
            fprintf(stderr,"[ios] message rights rejected at %u: name=%#x disposition=%u kind=%d send_refs=%u transferred=%d\n",
                    i,n,d[10],(n>>8)&&(n>>8)<=ios_port_count?(int)ios_ports[(n>>8)-1].kind:-1,
                    (n>>8)&&(n>>8)<=ios_port_count?(unsigned)ios_ports[(n>>8)-1].send_refs:0,
                    (n>>8)&&(n>>8)<=ios_port_count?ios_ports[(n>>8)-1].receive_transferred:0);
        }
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
    if (voucher_right == 17) ios_ports[(voucher >> 8)-1].send_refs--;
    if (dest == ios_logd_service) {
        /* logd is not run: its log stream messages are consumed here, rights included. */
        for (uint32_t k = 0; k < count; k++) {
            const uint8_t *d = m->bytes+28+12*k;
            uint32_t name = read_le32(d);
            if (name && name != UINT32_MAX && getenv("LUNARIA_TRACE_LOGD") && (name >> 8) && (name >> 8) <= ios_port_count && ios_ports[(name >> 8)-1].kind == IOS_MEMORY_ENTRY) {
                const struct ios_port *e = &ios_ports[(name >> 8)-1];
                const uint8_t *text = e->memory_base ? arm_exec_a64_image_pointer(e->memory_base, e->memory_size < 4096 ? e->memory_size : 4096, 1) : NULL;
                if (text) {
                    fprintf(stderr, "[ios] logd buffer:");
                    for (size_t q = 0; q < (e->memory_size < 4096 ? e->memory_size : 4096); q++)
                        if (text[q] >= 32 && text[q] < 127) fputc(text[q], stderr);
                    fputc('\n', stderr);
                }
            }
            if (name && name != UINT32_MAX && d[10] == 16) ios_ports[(name >> 8)-1].reapable = 1;
            if (name && name != UINT32_MAX && d[10] == 17) ios_port_reap(&ios_ports[(name >> 8)-1]);
        }
        free(m);
        r[0] = 0;
        return 0;
    }
    if (ios_port_is(dest, IOS_SERVICE) && read_le32(msg+20) == 0x77303074 &&
        count == 2 && size == 52) {
        for (uint32_t j = 0; j < count; j++) {
            const uint8_t *d = m->bytes + 28 + 12*j;
            const uint8_t *peer = m->bytes + 28 + 12*(1-j);
            uint32_t name = read_le32(d);
            if (d[10] == 16 && ios_service_destination(name)) {
                struct ios_port *client = &ios_ports[(name >> 8)-1];
                client->xpc_service = dest;
                if (ios_port_is(read_le32(peer), IOS_RECEIVE))
                    client->xpc_peer = read_le32(peer);
            }
        }
        if (service->host_receiver) {
            free(m);
            r[0] = 0;
            return 0;
        }
    }
    if (local) {
        /* Port descriptors carry rights in transit until the receiver copies them out. */
        uint32_t head[] = {(bits & 0x80000000) | (17u<<8) | (voucher ? 17u<<16 : 0),
                           size,0,dest,voucher};
        memcpy(m->bytes,head,sizeof head);
        m->local_rights = 1;
    }
    if (service->last) service->last->next = m;
    else service->first = m;
    service->last = m;
    service->queued++;
    if (local) ios_wake_receivers(dest);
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
static int ios_notify_shm_open(const char *name, unsigned flags)
{
    if (strcmp(name, "apple.shm.notification_center")) return -2;
    if ((flags & 3) != O_RDONLY) return -13;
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



/* MIG port descriptors are 12 bytes in both ABIs, OOL descriptors grow by four. */
static int ios_notify_message(uint8_t *msg, uint32_t options, uint32_t sent,
                              uint32_t capacity, uint32_t port, int wide, uint32_t *result)
{
    if (sent < 24 || !ios_notify_service || read_le32(msg+8) != ios_notify_service) return -1;
    uint32_t id = read_le32(msg+20);
    unsigned delta = wide ? 4 : 0;
    int deliver = id == 78945698 && sent == 68+delta && options == 1 &&
                  !read_le32(msg+12);
    int plain = id == 78945694 && sent == 56+delta && options == 1 && !read_le32(msg+12);
    int cancel = id == 78945699 && sent == 36 && options == 1 && !read_le32(msg+12);
    if (!plain && !deliver && !cancel && (options != 3 || !ios_port_is(port, IOS_REPLY) ||
        read_le32(msg+12) != port)) return -1;
    int by_name = id == 78945700 && sent == 40;
    if (by_name || ((cancel || id == 78945679 || id == 78945681 || id == 78945701) && sent == 36)) {
        uint32_t token = read_le32(msg+32);
        struct ios_notify_registration **link = &ios_notify_clients;
        if (by_name) {
            uint64_t name_id = read_le64(msg+32);
            while (*link && (*link)->name_id != name_id) link = &(*link)->next;
        } else {
            while (*link && (*link)->token != token) link = &(*link)->next;
        }
        uint32_t status = *link ? 0 : by_name ? 1 : 2; /* NOTIFY_STATUS_INVALID_TOKEN */
        uint32_t size = id == 78945701 ? 56 : (id == 78945681 || by_name) ? 48 : 40;
        if (!cancel && capacity < size+8) { *result = 0x10004004; return 0; }
        uint32_t reply[16] = {18u << 8, size, 0, port, 0, id+100, 0, 1};
        if (!cancel && id != 78945679) {
            if (*link && id == 78945701) {
                reply[11] = (uint32_t)(*link)->name_id;
                reply[12] = (*link)->name_id >> 32;
            }
            if (*link && !strcmp((*link)->name, "com.apple.system.notify.ipc_version")) {
                reply[9] = 2; /* notifyd IPC protocol */
                reply[10] = ios_notify_pid(); /* guest notifyd PID */
            }
        } else if (*link) {
            struct ios_notify_registration *reg = *link;
            *link = reg->next;
            free(reg);
        }
        if (cancel) { *result = 0; return 0; }
        reply[size/4-1] = status;
        reply[size/4] = 0;
        reply[size/4+1] = 8;
        memcpy(msg, reply, size+8);
        *result = 0;
        return 0;
    }
    int check = id == 78945695 && sent == 56+delta;
    if ((!plain && !deliver && !check && (id != 78945669 || sent != 52+delta)) || read_le32(msg+24) != (deliver ? 2u : 1u) ||
        read_le32(msg+36) != 0x01000100) return -1;
    uint64_t name = wide ? read_le64(msg+28) : read_le32(msg+28);
    uint32_t len = read_le32(msg+(wide ? 40 : 32));
    uint32_t extra = deliver ? 12 : 0, delivery_port = 0;
    if (deliver) {
        delivery_port = read_le32(msg+40+delta);
        if (read_le32(msg+48+delta) != (17u << 16) ||
            !ios_port_is(delivery_port, IOS_RECEIVE) ||
            !ios_ports[(delivery_port >> 8)-1].send_refs) return -1;
    }
    if (!len || len != read_le32(msg+48+delta+extra) || !name || (!wide && name > UINT32_MAX-len) ||
        (uint64_t)len + sizeof(struct ios_notify_registration)+1 > SIZE_MAX) return -1;
    if (!plain && !deliver && capacity < (check ? 64u : 52u)) { *result = 0x10004004; return 0; }
    struct ios_notify_registration *reg = malloc(sizeof *reg + (size_t)len + 1);
    if (!reg) return -1;
    if (wide) {
        const void *src = arm_exec_a64_image_pointer(name, len, 1);
        if (!src) { free(reg); return -1; }
        memcpy(reg->name, src, len);
    } else ios_copy_from_guest((uint8_t *)reg->name, name, len);
    reg->name[len] = 0;
    reg->delivery_port = delivery_port;
    reg->token = (plain || check || deliver) ? read_le32(msg+52+delta+extra) : (ios_notify_clients ? ios_notify_clients->token+1 : 1);
    if (plain || check || deliver) {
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
    if (plain || deliver) {
        if (deliver) ios_ports[(delivery_port >> 8)-1].send_refs--;
        *result = 0;
        return 0;
    }
    uint32_t size = check ? 56 : 44;
    uint32_t reply[] = {18u << 8, size, 0, port, 0, id+100, 0, 1, 0,
                        reg->token, 0, 0, 0, 0, 0, 8};
    if (check) {
        reply[9] = sizeof ios_notify_slots;
        reply[10] = reg->slot;
        reply[11] = (uint32_t)reg->name_id;
        reply[12] = reg->name_id >> 32;
    }
    reply[size/4+1] = 8;
    memcpy(msg, reply, size+8);
    *result = 0;
    return 0;
}

static int ios_notify_rpc(uint32_t *r)
{
    uint8_t msg[68];
    if (r[2] > sizeof msg || r[0] > UINT32_MAX-sizeof msg) return -1;
    uint32_t addr = r[0], result = 0;
    ios_copy_from_guest(msg, addr, r[2]);
    if (ios_notify_message(msg, r[1], r[2], r[3], r[4], 0, &result)) return -1;
    if (!result && (r[1] & 2)) ios_copyout(addr, msg, read_le32(msg+4)+8);
    r[0] = result;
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
    if ((desc & ~1u) != 0x01000100 || !ios_is_voucher(voucher))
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

static int ios_short_bsdinfo(uint32_t pid_arg, uint64_t length, uint32_t fields[16], int wide)
{
    uint32_t pid = (uint32_t)getpid();
    if (pid_arg != pid) return -3;
    if (length < 64) return -12;
    fields[0] = fields[2] = pid;
    fields[1] = 1;
    fields[3] = 2;
    fields[8] = wide ? 0x10 : 0; /* SRUN, launchd child */
    fields[9] = fields[11] = fields[13] = ios_uid;
    fields[10] = fields[12] = fields[14] = ios_gid;
    memcpy(fields+4, ios_proc_comm, sizeof ios_proc_comm);
    fields[15] = 0;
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

static void ios_region_info(void *out, uint64_t base, uint64_t size, uint32_t prot,
                            uint32_t maxprot, uint64_t offset, const struct stat *st)
{
    uint32_t words[62] = {
        [0] = prot, [1] = maxprot, [2] = 1, [3] = 2,
        [4] = offset, [5] = offset >> 32,
        [20] = base, [21] = base >> 32, [22] = size, [23] = size >> 32,
        [24] = st->st_dev, [25] = (uint16_t)st->st_mode | ((uint32_t)(uint16_t)st->st_nlink << 16),
        [26] = st->st_ino, [27] = (uint64_t)st->st_ino >> 32, [28] = st->st_uid, [29] = st->st_gid,
        [30] = st->st_atim.tv_sec, [32] = st->st_atim.tv_nsec,
        [34] = st->st_mtim.tv_sec, [36] = st->st_mtim.tv_nsec,
        [38] = st->st_ctim.tv_sec, [40] = st->st_ctim.tv_nsec,
        [46] = st->st_size, [47] = (uint64_t)st->st_size >> 32,
        [48] = st->st_blocks, [49] = (uint64_t)st->st_blocks >> 32, [50] = st->st_blksize,
        [53] = st->st_rdev, [58] = 1 /* VREG */
    };
    memcpy(out, words, sizeof words);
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
    uint32_t words[reply_size/4] = {0};
    ios_region_info(words, base, size, prot, prot, offset, &st);
    for (size_t i = 0; i < reply_size/4; i++) arm_exec_write32(r[5] + 4*i, words[i]);
    ios_copyout(r[5] + path_offset, (const uint8_t *)path, length);
    return reply_size;
}

static unsigned ios_pack_attrs(char *path, const struct stat *st, uint32_t attrs,
                               uint32_t words[263], size_t capacity)
{
    unsigned used = 1;
    if (attrs & 1) used += 2;
    if (attrs & 2) words[used++] = st->st_dev;
    if (attrs & 8) {
        unsigned kind = (st->st_mode >> 12) & 15;
        static const uint8_t vnode_types[16] = {[1]=7, [2]=4, [4]=2, [6]=3, [8]=1, [10]=5, [12]=6};
        words[used++] = vnode_types[kind];
    }
    if (attrs & 32) { words[used++] = st->st_ino; words[used++] = 0; }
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
    if (bytes > capacity) bytes = capacity;
    words[0] = bytes;
    return bytes;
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
    unsigned bytes = ios_pack_attrs(path, &st, attrs, words, r[3]);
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
        case -91: regs[0] = ios_timer_create(); return 0;
        case -92: regs[0] = ios_drop_receive(regs[0], 1); return 0;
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
            if (!error) error = ios_file_access(path, regs[1], 0);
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
            uint8_t address[106];
            int result;
            if (regs[2] < 3 || regs[2] > sizeof address) result = -22;
            else if (!regs[1] || regs[1] > UINT32_MAX-regs[2]) result = -14;
            else {
                ios_copy_from_guest(address, regs[1], regs[2]);
                result = ios_local_connect(regs[0], address, regs[2]);
            }
            regs[0] = -result;
            *cpsr = (*cpsr & ~(1u << 29)) | ((uint32_t)(result < 0) << 29);
            return 0;
        }
#endif
        case 97: { /* socket(AF_LOCAL) */
            if (regs[0] != 1) break;
            int result = ios_local_socket(regs[1], regs[2]);
            regs[0] = result < 0 ? -result : result;
            *cpsr = (*cpsr & ~(1u << 29)) | ((uint32_t)(result < 0) << 29);
            return 0;
        }
        case 331: { /* __disable_threadsignal: permanent for this uthread */
            regs[0] = ios_disable_threadsignal(arm_exec_a32_image_tid());
            *cpsr = (*cpsr & ~(1u << 29)) | ((uint32_t)(regs[0] != 0) << 29);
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
            char name[1024];
            int result = ios_guest_path(regs[0], name);
            if (!result) result = ios_notify_shm_open(name, regs[1]);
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
                else if (regs[2] == 13) {
                    uint32_t fields[16];
                    result = ios_short_bsdinfo(regs[1], regs[6], fields, 0);
                    if (result > 0) {
                        if (!regs[5] || regs[5] > UINT32_MAX-63) result = -14;
                        else ios_copyout(regs[5], (uint8_t *)fields, sizeof fields);
                    }
                }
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
            regs[0] = error ? error : ios_pthread_features;
            *cpsr = (*cpsr & ~(1u << 29)) | ((uint32_t)(error != 0) << 29);
            return 0;
        }
        case 367: /* workq_open is idempotent after bsdthread_register */
        case 368: { /* workq_kernreturn */
            int error = ios_workq_init(regs[12], regs[0], regs[2], regs[3]);
            if (error < 0) break;
            regs[0] = error;
            *cpsr = (*cpsr & ~(1u << 29)) | ((uint32_t)(error != 0) << 29);
            return 0;
        }
        case 374: {
            int result;
            uint64_t args[] = {regs[0], regs[1], regs[2], regs[3], regs[4]};
            if (ios_workq_kevent(args, arm_exec_read32(regs[13]+28), 0, &result)) {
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
            regs[0]=sysctl32(regs);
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
            if (!ios_bootstrap_rpc(regs) || !ios_bootstrap_send(regs) || !ios_notify_rpc(regs) || !ios_display_rpc(regs) || !ios_render_rpc(regs) || !ios_service_send(regs, NULL) || !ios_host_rpc(regs))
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
                port->make_send_count++;
                if (port->send_refs < 65535) port->send_refs++;
                regs[0] = 0;
            }
            return 0;
        }
        case -17: /* mach_port_destroy */
            if (!ios_port_is(regs[0], IOS_TASK)) regs[0] = 4;
            else if (ios_port_is(regs[1], IOS_PORT_SET)) regs[0] = ios_port_set_refs(regs[0], regs[1], -1);
            else regs[0] = ios_drop_receive(regs[1], 0);
            return 0;
        case -19: /* mach_port_mod_refs */
            if (regs[2] == 1) {
                if (!ios_port_is(regs[0], IOS_TASK)) regs[0] = 4;
                else if (!ios_port_is(regs[1], IOS_RECEIVE) && !ios_port_is(regs[1], IOS_REPLY)) regs[0] = 17;
                else if ((int32_t)regs[3] == -1) regs[0] = ios_drop_receive(regs[1], 0);
                else regs[0] = regs[3] ? 18 : 0;
                return 0;
            }
            if (regs[2] == 3) {
                regs[0] = ios_port_set_refs(regs[0], regs[1], (int32_t)regs[3]);
                return 0;
            }
            if (regs[2] != 0) break;
            regs[0] = ios_port_send_refs(regs[0], regs[1], (int32_t)regs[3], 0);
            return 0;
        case -18:
            regs[0] = ios_port_send_refs(regs[0], regs[1], -1, 1);
            return 0;
        case -12: { /* mach_vm_deallocate */
            uint64_t size = regs[3] | ((uint64_t)regs[4] << 32);
            regs[0]=mach_deallocate32(regs[0],regs[1]|((uint64_t)regs[2]<<32),size);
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
                if (ios_ports[(name>>8)-1].first) arm_exec_a64_image_wake_port(set);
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
            uint32_t name;
            int code = ios_port_construct(arm_exec_read32(options), arm_exec_read32(options+4),
                                          regs[2] | ((uint64_t)regs[3] << 32), &name);
            if (code < 0) break;
            if (!code) arm_exec_write32(out, name);
            regs[0] = code;
            return 0;
        }
        case -26: regs[0] = ios_port_acquire(IOS_REPLY); return 0;
        case -27: regs[0] = ios_current_thread_port(arm_exec_a32_image_tid(), 1); return 0;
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

/* Apps linked for iOS 15+ carry LC_DYLD_CHAINED_FIXUPS, which the iOS 10/11
 * dyld in the shared-cache root cannot read.  Rewrite such an arm64 image into
 * the equivalent LC_DYLD_INFO_ONLY form: chain slots become plain rebased
 * pointers and the rebase/bind opcodes are appended to __LINKEDIT.  Returns the
 * (possibly reallocated) image, or NULL on a malformed one. */
struct ios_buf { uint8_t *p; size_t n, cap; };

static int ios_buf_put(struct ios_buf *b, const void *d, size_t n)
{
    if (b->n+n > b->cap) {
        size_t cap = b->cap ? b->cap*2 : 4096;
        while (cap < b->n+n) cap *= 2;
        uint8_t *p = realloc(b->p, cap);
        if (!p) return -1;
        b->p = p; b->cap = cap;
    }
    memcpy(b->p+b->n, d, n);
    b->n += n;
    return 0;
}
static int ios_buf_u8(struct ios_buf *b, unsigned v) { uint8_t c = v; return ios_buf_put(b,&c,1); }
static int ios_buf_uleb(struct ios_buf *b, uint64_t v)
{
    do { unsigned c = v & 127; v >>= 7; if (ios_buf_u8(b, c | (v ? 128 : 0))) return -1; } while (v);
    return 0;
}
static int ios_buf_sleb(struct ios_buf *b, int64_t v)
{
    for (;;) {
        unsigned c = v & 127;
        v >>= 7;
        int done = (!v && !(c & 64)) || (v == -1 && (c & 64));
        if (ios_buf_u8(b, c | (done ? 0 : 128))) return -1;
        if (done) return 0;
    }
}
/* Names the guest's runtime-supplement dylib exports (libMetalHost.dylib, see the end of ios_metal.c).
 * Chained-fixup imports of such a name are bound by flat lookup: the system library an iOS 15 app expects
 * to hold it (libobjc, libSystem) is the older one of this image and does not. */
static const char *ios_system_file64(const char *, const char *, char[PATH_MAX]);
static const uint8_t *ios_arm64_slice(const uint8_t *, size_t, size_t *);
static const uint8_t *ios_compat_trie;
static size_t ios_compat_trie_size;

static void ios_compat_load(void)
{
    static int loaded;
    if (loaded++) return;
    char path[PATH_MAX];
    const char *root = ios_system_file64("LUNARIA_IOS_ROOT", "usr/lib/libMetalHost.dylib", path);
    if (!root || !strstr(root, "libMetalHost.dylib")) return;
    int fd = open(root, O_RDONLY | O_CLOEXEC);
    struct stat st;
    if (fd < 0) return;
    uint8_t *map = !fstat(fd, &st) && st.st_size > 32 ? mmap(NULL, st.st_size, PROT_READ, MAP_PRIVATE, fd, 0) : MAP_FAILED;
    close(fd);
    if (map == MAP_FAILED) return;
    size_t size = st.st_size;
    const uint8_t *image = ios_arm64_slice(map, size, &size);
    if (image && size > 32 && read_le32(image) == 0xfeedfacf) {
        const uint8_t *cmd = image+32;
        for (uint32_t i = 0; i < read_le32(image+16) && cmd+8 <= image+size; i++, cmd += read_le32(cmd+4)) {
            if (read_le32(cmd) == 0x22 || read_le32(cmd) == 0x80000022) {
                uint64_t off = read_le32(cmd+40), len = read_le32(cmd+44);
                if (off+len <= size) { ios_compat_trie = image+off; ios_compat_trie_size = len; }
                break;
            }
            if (!read_le32(cmd+4)) break;
        }
    }
}

static int ios_trie_uleb(const uint8_t **p, const uint8_t *end, uint64_t *v)
{
    *v = 0;
    for (unsigned shift = 0; *p < end && shift < 64; shift += 7) {
        uint8_t c = *(*p)++;
        *v |= (uint64_t)(c & 127) << shift;
        if (!(c & 128)) return 0;
    }
    return -1;
}

static int ios_compat_has(const char *name)
{
    const uint8_t *t = ios_compat_trie, *end = t+ios_compat_trie_size;
    uint64_t node = 0;
    while (t && node < ios_compat_trie_size) {
        const uint8_t *p = t+node;
        uint64_t size;
        if (ios_trie_uleb(&p, end, &size) || size > (uint64_t)(end-p)) return 0;
        if (!*name) return size != 0;
        p += size;
        if (p >= end) return 0;
        unsigned count = *p++;
        int next = 0;
        for (unsigned i = 0; i < count && p < end; i++) {
            const char *label = (const char *)p;
            size_t length = strnlen(label, end-p);
            if (length == (size_t)(end-p)) return 0;
            p += length+1;
            uint64_t child;
            if (ios_trie_uleb(&p, end, &child)) return 0;
            if (!strncmp(name, label, length)) { name += length; node = child; next = 1; break; }
        }
        if (!next) return 0;
    }
    return 0;
}

/* System libraries the app links but the shared cache of this iOS image lacks (it is older than the
 * app's deployment target: CoreServices, the Swift runtime, SwiftUI).  The symbols the app binds from
 * them are served by a generated dylib whose entry points report the missing symbol and stop. */
#define IOS_STUB_SVC 0x7fe0
static struct ios_stub_lib {
    char *path;
    char **sym;
    size_t n, cap;
    int fd;
    char alias[256];
} ios_stub_libs[64];
static unsigned ios_stub_count;

static void ios_stub_note(const char *path, const char *symbol)
{
    if (!symbol) symbol = "";
    unsigned i = 0;
    while (i < ios_stub_count && strcmp(ios_stub_libs[i].path, path)) i++;
    if (i == ios_stub_count) {
        if (i == sizeof ios_stub_libs / sizeof *ios_stub_libs) return;
        ios_stub_libs[i] = (struct ios_stub_lib){.path = strdup(path), .fd = -1};
        if (!ios_stub_libs[i].path) return;
        ios_stub_count++;
    }
    struct ios_stub_lib *lib = ios_stub_libs+i;
    if (lib->n == lib->cap) {
        size_t cap = lib->cap ? lib->cap*2 : 64;
        char **sym = realloc(lib->sym, cap*sizeof *sym);
        if (!sym) return;
        lib->sym = sym; lib->cap = cap;
    }
    char *copy = symbol[0] ? strdup(symbol) : NULL;
    if (copy) lib->sym[lib->n++] = copy;
}

static int ios_str_cmp(const void *a, const void *b) { return strcmp(*(char *const *)a, *(char *const *)b); }

/* Export trie of the sorted, unique names sym[lo..hi): the node for the names sharing their first
 * `depth` bytes.  Names are symbols of a generated dylib, so name i sits at 16384+16*i. */
static int ios_trie_emit(struct ios_buf *b, char **sym, size_t lo, size_t hi, size_t depth)
{
    struct ios_buf info = {0};
    if (!sym[lo][depth]) {
        if (ios_buf_u8(&info, 0) || ios_buf_uleb(&info, 16384+16*(uint64_t)lo)) { free(info.p); return -1; }
        lo++;
    }
    int bad = ios_buf_uleb(b, info.n) || (info.n && ios_buf_put(b, info.p, info.n));
    free(info.p);
    if (bad) return -1;
    size_t groups = 0, ends[256], starts[256];
    for (size_t i = lo; i < hi; groups++) {
        size_t j = i+1;
        while (j < hi && sym[j][depth] == sym[i][depth]) j++;
        if (groups == 256) return -1;
        starts[groups] = i; ends[groups] = j; i = j;
    }
    if (ios_buf_u8(b, (unsigned)groups)) return -1;
    size_t patch[256], prefix[256];
    for (size_t g = 0; g < groups; g++) {
        size_t common = depth+1;
        while (sym[starts[g]][common] && sym[starts[g]][common] == sym[ends[g]-1][common]) common++;
        prefix[g] = common;
        if (ios_buf_put(b, sym[starts[g]]+depth, common-depth) || ios_buf_u8(b, 0)) return -1;
        patch[g] = b->n;
        if (ios_buf_put(b, "\200\200\0", 3)) return -1;
    }
    for (size_t g = 0; g < groups; g++) {
        size_t at = b->n;
        b->p[patch[g]] = 0x80 | (at & 127); b->p[patch[g]+1] = 0x80 | ((at >> 7) & 127); b->p[patch[g]+2] = (at >> 14) & 127;
        if (at >> 21 || ios_trie_emit(b, sym, starts[g], ends[g], prefix[g])) return -1;
    }
    return 0;
}

/* Build the dylib image for one library: __TEXT holds a 16-byte trap per symbol, __LINKEDIT the export trie. */
static int ios_stub_build(struct ios_stub_lib *lib, size_t first_index)
{
    qsort(lib->sym, lib->n, sizeof *lib->sym, ios_str_cmp);
    size_t n = 0;
    for (size_t i = 0; i < lib->n; i++)
        if (!n || strcmp(lib->sym[n-1], lib->sym[i])) lib->sym[n++] = lib->sym[i]; else free(lib->sym[i]);
    lib->n = n;
    struct ios_buf trie = {0};
    uint64_t text_size = 16384+((n*16+16383) & ~(size_t)16383);
    if (n ? ios_trie_emit(&trie, lib->sym, 0, n, 0) : ios_buf_put(&trie, "\0\0", 2)) { free(trie.p); return -1; }
    size_t name_len = strlen(lib->path)+1, id_size = (24+name_len+7) & ~(size_t)7;
    size_t alias_len = lib->alias[0] ? strlen(lib->alias)+1 : 0, alias_size = alias_len ? (24+alias_len+7) & ~(size_t)7 : 0;
    size_t cmds_size = 72+72+id_size+alias_size+48+24+80, trie_size = (trie.n+7) & ~(size_t)7;
    if (32+cmds_size > 16384) { free(trie.p); return -1; }
    size_t link_size = trie_size+8+8; /* trie, empty symtab, 8 bytes of strings */
    size_t total = text_size+link_size;
    uint8_t *img = calloc(1, total);
    if (!img) { free(trie.p); return -1; }
    uint32_t hdr[8] = {0xfeedfacf, 0x0100000c, 0, 6 /* MH_DYLIB */, alias_len ? 7u : 6u, (uint32_t)cmds_size, 0x00100085, 0};
    memcpy(img, hdr, 32);
    uint8_t *c = img+32;
    #define PUT32(v) do { uint32_t x_ = (v); memcpy(c, &x_, 4); c += 4; } while (0)
    #define PUT64(v) do { uint64_t x_ = (v); memcpy(c, &x_, 8); c += 8; } while (0)
    PUT32(0x19); PUT32(72); memcpy(c, "__TEXT", 6); c += 16; PUT64(0); PUT64(text_size); PUT64(0); PUT64(text_size);
    PUT32(5); PUT32(5); PUT32(0); PUT32(0);
    PUT32(0x19); PUT32(72); memcpy(c, "__LINKEDIT", 10); c += 16; PUT64(text_size); PUT64((link_size+16383) & ~(size_t)16383);
    PUT64(text_size); PUT64(link_size); PUT32(1); PUT32(1); PUT32(0); PUT32(0);
    PUT32(0xd); PUT32(id_size); PUT32(24); PUT32(2); PUT32(0x10000); PUT32(0x10000);
    memcpy(c, lib->path, name_len); c += id_size-24;
    if (alias_len) {
        PUT32(0x8000001f); PUT32(alias_size); PUT32(24); PUT32(2); PUT32(0x10000); PUT32(0x10000);
        memcpy(c, lib->alias, alias_len); c += alias_size-24;
    }
    PUT32(0x80000022); PUT32(48); PUT32(0); PUT32(0); PUT32(0); PUT32(0); PUT32(0); PUT32(0); PUT32(0); PUT32(0);
    PUT32((uint32_t)text_size); PUT32((uint32_t)trie.n);
    PUT32(2); PUT32(24); PUT32((uint32_t)(text_size+trie_size)); PUT32(0); PUT32((uint32_t)(text_size+trie_size)); PUT32(8);
    PUT32(0xb); PUT32(80);
    #undef PUT32
    #undef PUT64
    memcpy(img+text_size, trie.p, trie.n);
    free(trie.p);
    for (size_t i = 0; i < n; i++) {
        uint32_t code[4] = {0xd2800011 | ((uint32_t)((first_index+i) & 0xffff) << 5),   /* movz x17, #index */
                            0xf2a00011 | ((uint32_t)(((first_index+i) >> 16) & 0xffff) << 5), /* movk x17, #hi, lsl 16 */
                            0xd2800010 | (IOS_STUB_SVC << 5), 0xd4001001};              /* movz x16, #svc; svc #0x80 */
        memcpy(img+16384+16*i, code, sizeof code);
    }
#ifdef __linux__
    int fd = memfd_create("lunaria-stub", MFD_CLOEXEC);
#else
    int fd = -1;
#endif
    if (fd < 0 || write(fd, img, total) != (ssize_t)total) { if (fd >= 0) close(fd); free(img); return -1; }
    free(img);
    lib->fd = fd;
    return 0;
}

static const char *ios_stub_name(uint64_t index)
{
    for (unsigned i = 0; i < ios_stub_count; i++) {
        if (index < ios_stub_libs[i].n) return ios_stub_libs[i].sym[index];
        index -= ios_stub_libs[i].n;
    }
    return NULL;
}

static int ios_cache_has(const struct ios_cache *cache, const char *path)
{
    const uint8_t *d = cache->bytes;
    uint32_t images = read_le32(d+24), count = read_le32(d+28);
    for (uint32_t i = 0; i < count; i++) {
        uint32_t name = read_le32(d+images+32*(size_t)i+24);
        if (name < cache->size && !strncmp((const char *)d+name, path, cache->size-name)) return 1;
    }
    return 0;
}

static void ios_stub_install(const struct ios_cache *cache)
{
    size_t index = 0;
    for (unsigned i = 0; i < ios_stub_count; i++) {
        struct ios_stub_lib *lib = ios_stub_libs+i;
        static const char frameworks[] = "/System/Library/Frameworks/";
        if (ios_cache_has(cache, lib->path)) goto skip;
        /* a framework made public by a later iOS lived under PrivateFrameworks in this one */
        if (!strncmp(lib->path, frameworks, sizeof frameworks-1)) {
            char alias[256];
            snprintf(alias, sizeof alias, "/System/Library/PrivateFrameworks/%s", lib->path+sizeof frameworks-1);
            if (ios_cache_has(cache, alias)) {
                snprintf(lib->alias, sizeof lib->alias, "%s", alias);
                lib->n = 0;
            }
        }
        if (!lib->alias[0] && !lib->n) goto skip;
        if (ios_stub_build(lib, index)) {
skip:
            for (size_t j = 0; j < lib->n; j++) free(lib->sym[j]);
            lib->n = 0;
            continue;
        }
        fprintf(stderr, "[ios] %s is not in the system image: %s%s\n", lib->path,
                lib->alias[0] ? "re-exporting " : "generated dylib for its imports", lib->alias);
        index += lib->n;
    }
}

struct ios_fix { uint32_t import; int seg; uint64_t off; int64_t addend; };
static int ios_fix_cmp(const void *a, const void *b)
{
    const struct ios_fix *x = a, *y = b;
    if (x->import != y->import) return x->import < y->import ? -1 : 1;
    if (x->addend != y->addend) return x->addend < y->addend ? -1 : 1;
    if (x->seg != y->seg) return x->seg - y->seg;
    return x->off < y->off ? -1 : x->off > y->off;
}

struct ios_segmap { unsigned n; uint64_t vm[32], off[32], size[32]; };
/* File offset of the len bytes at vm address `vm`, if one segment's file data holds them. */
static int ios_segmap_off(const struct ios_segmap *map, uint64_t vm, uint64_t len, uint64_t *out)
{
    for (unsigned i = 0; i < map->n; i++)
        if (vm >= map->vm[i] && vm-map->vm[i] <= map->size[i] && len <= map->size[i]-(vm-map->vm[i])) {
            *out = map->off[i]+(vm-map->vm[i]);
            return 1;
        }
    return 0;
}

static bool ios_needs_fixups(const uint8_t *data, size_t length, uint64_t total)
{
    /* A short first inflate block cannot rule out an ARM64 header. */
    return total >= 32 && (length < 8 ||
           (read_le32(data) == 0xfeedfacf && read_le32(data + 4) == 0x0100000c));
}

/* Return an owned member, converting chained ARM64 fixups once. */
static uint8_t *ios_convert_member(uint8_t *file, size_t *size)
{
    if (!file) goto invalid;
    size_t n = *size;
    if (!ios_needs_fixups(file, n, n)) return file;
    uint32_t ncmds = read_le32(file+16), sizeofcmds = read_le32(file+20);
    if (sizeofcmds > n-32) return file;
    uint8_t *cmds = file+32, *end = cmds+sizeofcmds, *chained = NULL, *trie = NULL;
    uint64_t base = UINT64_MAX, first_data = UINT64_MAX;
    unsigned segs = 0, dylibs = 0;
    uint64_t seg_vm[32], seg_off[32], seg_size[32];
    const uint8_t *seg_cmd[32];
    int has_linkedit = 0, classic = 0;
    const char *dylib_name[256] = {0};
    uint8_t dylib_weak[256] = {0};
    uint8_t *cmd = cmds;
    for (uint32_t i = 0; i < ncmds; i++) {
        if (end-cmd < 8 || read_le32(cmd+4) < 8 || read_le32(cmd+4) > (size_t)(end-cmd)) goto invalid;
        uint32_t type = read_le32(cmd), len = read_le32(cmd+4);
        if (type == 0x80000034) chained = cmd;
        else if (type == 0x80000033) trie = cmd;
        else if (type == 0x22 || type == 0x80000022) classic = 1;
        else if (type == 0x19) {
            if (len < 72 || segs == 32) goto invalid;
            if (!read_le64(cmd+40) && read_le64(cmd+48)) base = read_le64(cmd+24);
            if (!strncmp((const char *)cmd+8, "__LINKEDIT", 16)) has_linkedit = 1;
            seg_cmd[segs] = cmd;
            seg_vm[segs] = read_le64(cmd+24); seg_off[segs] = read_le64(cmd+40); seg_size[segs] = read_le64(cmd+48);
            segs++;
            for (uint32_t j = 0; j < read_le32(cmd+64); j++) {
                const uint8_t *s = cmd+72+80*j;
                uint32_t off = read_le32(s+48);
                if (off && read_le32(s+64) != 1 && off < first_data) first_data = off;
            }
        } else if (type == 0xc || type == 0x80000018 || type == 0x8000001f || type == 0x20 || type == 0x80000023) {
            if (dylibs < 256 && len > 24 && read_le32(cmd+8) < len) {
                dylib_name[dylibs] = (const char *)cmd+read_le32(cmd+8);
                dylib_weak[dylibs] = type == 0x80000018;
            }
            dylibs++;
        }
        cmd += len;
    }
    for (unsigned i = 0; i < dylibs && i < 256; i++)
        if (dylib_name[i] && dylib_name[i][0] == '/' && !dylib_weak[i]) ios_stub_note(dylib_name[i], NULL);
    if (!chained || classic) return file;
    ios_compat_load();
    if (!has_linkedit || base == UINT64_MAX || read_le32(chained+4) != 16) goto invalid;
    uint64_t cf_off = read_le32(chained+8), cf_size = read_le32(chained+12);
    if (cf_off > n || cf_size > n-cf_off || cf_size < 28) goto invalid;
    const uint8_t *cf = file+cf_off;
    uint32_t starts = read_le32(cf+4), imports = read_le32(cf+8), symbols = read_le32(cf+12),
             count = read_le32(cf+16), format = read_le32(cf+20);
    if (starts > cf_size-4 || imports > cf_size || symbols > cf_size || (format != 1 && format != 2) ||
        count > (cf_size-imports)/(format == 1 ? 4 : 8)) goto invalid;
    /* the load command area must fit one 48-byte command in place of 16 (+16 if the trie is moved) */
    uint32_t remove_bytes = 16 + (trie ? 16 : 0);
    if (32u+sizeofcmds-remove_bytes+48+72 > first_data) goto invalid;

    struct ios_fix *fix = NULL;
    size_t nfix = 0, capfix = 0;
    struct ios_buf rebase = {0}, bind = {0};
    uint32_t nseg = read_le32(cf+starts);
    int fail = 0;
    /* pass 1: collect rebases (in place rewrite) and binds */
    size_t rb_cap = 0, rb_n = 0;
    struct { int seg; uint64_t off; } *rb = NULL;
    for (uint32_t s = 0; s < nseg && !fail; s++) {
        uint32_t so = read_le32(cf+starts+4+4*s);
        if (!so) continue;
        if (s >= segs || starts+so > cf_size-22) { fail = 1; break; }
        const uint8_t *si = cf+starts+so;
        uint32_t page_size = si[4] | si[5]<<8, pformat = si[6] | si[7]<<8, pages = si[20] | si[21]<<8;
        uint64_t soff = read_le64(si+8);
        if ((pformat != 2 && pformat != 6) || !page_size ||
            starts+so+22+2u*pages > cf_size) { fail = 1; break; }
        for (uint32_t pg = 0; pg < pages && !fail; pg++) {
            uint32_t ps = si[22+2*pg] | si[23+2*pg]<<8;
            if (ps == 0xffff) continue;
            if (ps & 0x8000) { fail = 1; break; }
            uint64_t at = soff + (uint64_t)pg*page_size + ps; /* offset within the image (file == vm layout of segment) */
            for (;;) {
                uint64_t foff = at - (seg_vm[s]-base) + seg_off[s];
                if (at < seg_vm[s]-base || at-(seg_vm[s]-base) >= seg_size[s] || foff+8 > n) { fail = 1; break; }
                uint64_t v = read_le64(file+foff);
                uint32_t next = (v >> 51) & 0xfff;
                if (v >> 63) {
                    uint32_t ord = v & 0xffffff;
                    if (ord >= count) { fail = 1; break; }
                    int64_t addend = (v >> 24) & 0xff;
                    if (format == 2) addend = (int32_t)read_le32(file+cf_off+imports+8*ord+4);
                    if (nfix == capfix) {
                        capfix = capfix ? capfix*2 : 1024;
                        struct ios_fix *f = realloc(fix, capfix*sizeof *fix);
                        if (!f) { fail = 1; break; }
                        fix = f;
                    }
                    fix[nfix++] = (struct ios_fix){ord, (int)s, foff-seg_off[s], addend};
                    memset(file+foff, 0, 8);
                } else {
                    uint64_t target = v & 0xfffffffffull, high8 = (v >> 36) & 0xff;
                    uint64_t ptr = (pformat == 6 ? base+target : target) | (high8 << 56);
                    memcpy(file+foff, &ptr, 8);
                    if (rb_n == rb_cap) {
                        rb_cap = rb_cap ? rb_cap*2 : 65536;
                        void *p = realloc(rb, rb_cap*sizeof *rb);
                        if (!p) { fail = 1; break; }
                        rb = p;
                    }
                    rb[rb_n].seg = s; rb[rb_n].off = foff-seg_off[s]; rb_n++;
                }
                if (!next) break;
                at += (uint64_t)next*4;
            }
        }
    }
    /* iOS 14 emits method lists as 12-byte entries of self-relative offsets, which this image's libobjc cannot
     * read.  Rewrite each into the 24-byte pointer form, in a new writable segment after __LINKEDIT. */
    struct ios_buf lists = {0};
    uint64_t linkedit_vm = 0, linkedit_off = 0;
    unsigned link_index = 0;
    for (unsigned i = 0; i < segs; i++)
        if (!strncmp((const char *)seg_cmd[i]+8, "__LINKEDIT", 16)) { linkedit_vm = seg_vm[i]; linkedit_off = seg_off[i]; link_index = i; }
    if (link_index != segs-1) fail = 1;
    struct ios_segmap map = {segs, {0}, {0}, {0}};
    memcpy(map.vm, seg_vm, sizeof seg_vm); memcpy(map.off, seg_off, sizeof seg_off); memcpy(map.size, seg_size, sizeof seg_size);
    struct { uint64_t slot_off; size_t at; uint32_t count; } *moves = NULL;
    size_t nmoves = 0, capmoves = 0;
    /* pointers inside the new lists are not known until the segment's address is: remember the slots */
    for (unsigned si = 0; si < segs && !fail; si++) {
        const uint8_t *sc = seg_cmd[si];
        for (uint32_t j = 0; j < read_le32(sc+64) && !fail; j++) {
            const uint8_t *sect = sc+72+80*j;
            const char *name = (const char *)sect+0;
            int kind = !strncmp(name, "__objc_classlist", 16) || !strncmp(name, "__objc_nlclslist", 16) ? 1 :
                       !strncmp(name, "__objc_catlist", 16) || !strncmp(name, "__objc_nlcatlist", 16) ? 2 : 0;
            if (!kind) continue;
            uint64_t count_ = read_le64(sect+40)/8, first = read_le32(sect+48);
            if (first+8*count_ > n) { fail = 1; break; }
            for (uint64_t e = 0; e < count_ && !fail; e++) {
                uint64_t item = read_le64(file+first+8*e), at;
                uint64_t slots[4]; unsigned nslots = 0;
                if (!ios_segmap_off(&map, item, 64, &at)) continue;
                if (kind == 1) {
                    uint64_t bits = read_le64(file+at+32) & 0x7ffffffffff8ull, ro_at;
                    if (ios_segmap_off(&map, bits, 48, &ro_at)) slots[nslots++] = ro_at+32;
                    uint64_t meta = read_le64(file+at), meta_at, meta_ro_at;
                    if (ios_segmap_off(&map, meta, 48, &meta_at)) {
                        bits = read_le64(file+meta_at+32) & 0x7ffffffffff8ull;
                        if (ios_segmap_off(&map, bits, 48, &meta_ro_at)) slots[nslots++] = meta_ro_at+32;
                    }
                } else {
                    slots[nslots++] = at+16; slots[nslots++] = at+24;
                }
                for (unsigned k = 0; k < nslots && !fail; k++) {
                    uint64_t list = read_le64(file+slots[k]), list_at;
                    if (!list || !ios_segmap_off(&map, list, 8, &list_at)) continue;
                    uint32_t flags = read_le32(file+list_at), cnt = read_le32(file+list_at+4);
                    if (!(flags & 0x80000000u)) continue;
                    if (!ios_segmap_off(&map, list, 8+12*(uint64_t)cnt, &list_at)) { fail = 1; break; }
                    size_t mark = (lists.n+7) & ~(size_t)7;
                    uint32_t head[2] = {24, cnt};
                    uint8_t zero[8] = {0};
                    while (lists.n < mark) fail |= ios_buf_u8(&lists, 0);
                    fail |= ios_buf_put(&lists, head, 8);
                    for (uint32_t m = 0; m < cnt && !fail; m++) {
                        uint64_t field = list+8+12*(uint64_t)m, ptrs[3], target, target_at;
                        for (unsigned f = 0; f < 3; f++) {
                            int32_t rel = (int32_t)read_le32(file+list_at+8+12*(uint64_t)m+4*f);
                            target = field+4*f+(int64_t)rel;
                            /* the name is the address of a selector reference; the other two are the data itself */
                            if (f == 0) {
                                if (!ios_segmap_off(&map, target, 8, &target_at)) { fail = 1; break; }
                                target = read_le64(file+target_at);
                            }
                            ptrs[f] = target;
                        }
                        if (!fail) fail |= ios_buf_put(&lists, ptrs, 24);
                        (void)zero;
                    }
                    if (nmoves == capmoves) {
                        capmoves = capmoves ? capmoves*2 : 256;
                        void *np = realloc(moves, capmoves*sizeof *moves);
                        if (!np) { fail = 1; break; }
                        moves = np;
                    }
                    moves[nmoves].slot_off = slots[k]; moves[nmoves].at = mark; moves[nmoves].count = cnt; nmoves++;
                }
            }
        }
    }
    /* the new lists' pointers need rebasing like any other */
    for (size_t i = 0; i < nmoves && !fail; i++)
        for (uint32_t q = 0; q < 3*moves[i].count; q++) {
            if (rb_n == rb_cap) {
                rb_cap = rb_cap ? rb_cap*2 : 65536;
                void *np = realloc(rb, rb_cap*sizeof *rb);
                if (!np) { fail = 1; break; }
                rb = np;
            }
            rb[rb_n].seg = (int)link_index; rb[rb_n].off = moves[i].at+8+8*(uint64_t)q; rb_n++;
        }
    /* rebase opcodes: positions arrive in increasing order per segment */
    if (!fail) {
        fail |= ios_buf_u8(&rebase, 0x11);
        for (size_t i = 0; i < rb_n && !fail; ) {
            size_t j = i+1;
            while (j < rb_n && rb[j].seg == rb[i].seg && rb[j].off == rb[j-1].off+8) j++;
            fail |= ios_buf_u8(&rebase, 0x20 | rb[i].seg);
            fail |= ios_buf_uleb(&rebase, rb[i].off);
            fail |= ios_buf_u8(&rebase, 0x60);
            fail |= ios_buf_uleb(&rebase, j-i);
            i = j;
        }
        fail |= ios_buf_u8(&rebase, 0);
    }
    /* bind opcodes grouped by import and addend */
    if (!fail) {
        qsort(fix, nfix, sizeof *fix, ios_fix_cmp);
        uint32_t cur = UINT32_MAX; int64_t cur_addend = 0; int have_addend = 0;
        fail |= ios_buf_u8(&bind, 0x51);
        for (size_t i = 0; i < nfix && !fail; i++) {
            if (fix[i].import != cur) {
                uint32_t imp = fix[i].import;
                uint32_t lib, name_off, weak;
                if (format == 1) {
                    uint32_t w = read_le32(file+cf_off+imports+4*imp);
                    lib = w & 0xff; weak = (w >> 8) & 1; name_off = w >> 9;
                } else {
                    uint32_t w = read_le32(file+cf_off+imports+8*imp);
                    lib = w & 0xff; weak = (w >> 8) & 1; name_off = w >> 9;
                }
                if (symbols+name_off >= cf_size) { fail = 1; break; }
                const char *name = (const char *)cf+symbols+name_off;
                if (!memchr(name, 0, cf_size-symbols-name_off)) { fail = 1; break; }
                if (lib == 0xfd) lib = 0xfe; /* weak lookup (iOS 13+) is a flat lookup to this dyld */
                if (lib > 0 && lib != 0xfe && ios_compat_has(name)) lib = 0xfe; /* flat lookup */
                int8_t slib = (int8_t)lib;
                if (slib <= 0) fail |= ios_buf_u8(&bind, 0x30 | (slib & 15));
                else if (lib <= 15) fail |= ios_buf_u8(&bind, 0x10 | lib);
                else { fail |= ios_buf_u8(&bind, 0x20); fail |= ios_buf_uleb(&bind, lib); }
                if (lib > dylibs && slib > 0) { fail = 1; break; }
                if (slib > 0 && lib <= 256 && dylib_name[lib-1] && dylib_name[lib-1][0] == '/' &&
                    !dylib_weak[lib-1] && !weak) ios_stub_note(dylib_name[lib-1], name);
                fail |= ios_buf_u8(&bind, 0x40 | (weak ? 1 : 0));
                fail |= ios_buf_put(&bind, name, strlen(name)+1);
                cur = imp; have_addend = 0;
            }
            if (!have_addend || cur_addend != fix[i].addend) {
                fail |= ios_buf_u8(&bind, 0x60);
                fail |= ios_buf_sleb(&bind, fix[i].addend);
                cur_addend = fix[i].addend; have_addend = 1;
            }
            fail |= ios_buf_u8(&bind, 0x70 | fix[i].seg);
            fail |= ios_buf_uleb(&bind, fix[i].off);
            fail |= ios_buf_u8(&bind, 0x90);
        }
        fail |= ios_buf_u8(&bind, 0);
    }
    free(rb); free(fix);
    if (fail) goto fail_lists;

    /* The lists' segment sits in the file just before __LINKEDIT (which dyld wants last, in the file as in
     * memory), so __LINKEDIT and everything that points into it moves up by the segment's size. */
    size_t list_size = nmoves ? (lists.n+16383) & ~(size_t)16383 : 0, delta = list_size;
    uint32_t trie_off = trie ? read_le32(trie+8) : 0, trie_len = trie ? read_le32(trie+12) : 0;
    if (trie_off > n || trie_len > n-trie_off || linkedit_off > n) goto fail_lists;
    size_t at = (n+delta+7) & ~(size_t)7, rebase_at = at, bind_at = (at+rebase.n+7) & ~(size_t)7;
    size_t trie_at = (bind_at+bind.n+7) & ~(size_t)7;     /* dyld expects rebase, bind, weak, lazy, export in order */
    size_t total = trie_at+trie_len;
    size_t link_vsize = (total-(linkedit_off+delta)+16383) & ~(size_t)16383;
    uint64_t list_vm = linkedit_vm;
    uint8_t *grown = realloc(file, total);
    if (!grown) goto fail_lists;
    file = grown;
    cmds = file+32; end = cmds+sizeofcmds;
    memmove(file+linkedit_off+delta, file+linkedit_off, n-linkedit_off);
    memset(file+linkedit_off, 0, delta);
    memset(file+n+delta, 0, total-(n+delta));
    if (lists.n) memcpy(file+linkedit_off, lists.p, lists.n);
    for (size_t i = 0; i < nmoves; i++) {
        uint64_t vm = list_vm+moves[i].at;
        memcpy(file+moves[i].slot_off, &vm, 8);
    }
    free(lists.p); free(moves);
    memcpy(file+rebase_at, rebase.p, rebase.n);
    memcpy(file+bind_at, bind.p, bind.n);
    memmove(file+trie_at, file+trie_off+delta, trie_len);
    uint32_t export_off = trie_len ? (uint32_t)trie_at : 0, export_size = trie_len;
    size_t list_off = linkedit_off;
    /* rewalk commands against the reallocated buffer */
    uint8_t *old_cmds = malloc(sizeofcmds ? sizeofcmds : 1);
    if (!old_cmds) goto fail_bind;
    memcpy(old_cmds, cmds, sizeofcmds); /* the rebuilt list can outgrow the old one: read from a copy */
    uint8_t *w = old_cmds, *out = cmds;
    uint32_t kept = 0;
    for (uint32_t i = 0; i < ncmds; i++) {
        uint32_t type = read_le32(w), len = read_le32(w+4);
        if (type == 0x80000034) { w += len; continue; }
        if (type == 0x80000033) { w += len; continue; }
        uint8_t held[8192];
        if (len > sizeof held) { free(old_cmds); goto fail_bind; }
        memcpy(held, w, len);
        /* offsets into __LINKEDIT follow it */
        static const struct { uint32_t type; unsigned fields[6]; } relocated[] = {
            {0x2, {8, 16}}, {0xb, {32, 40, 48, 56, 64, 72}}, {0x1d, {8}}, {0x1e, {8}}, {0x26, {8}}, {0x29, {8}}, {0x2b, {8}}, {0x2e, {8}}};
        for (unsigned r = 0; r < sizeof relocated/sizeof *relocated; r++) {
            if (type != relocated[r].type) continue;
            for (unsigned f = 0; f < 6 && relocated[r].fields[f]; f++) {
                uint32_t off = read_le32(held+relocated[r].fields[f]);
                if (off) { off += (uint32_t)delta; memcpy(held+relocated[r].fields[f], &off, 4); }
            }
        }
        if (type == 0x19 && !strncmp((const char *)w+8, "__LINKEDIT", 16)) {
            uint64_t fsize = total - (read_le64(w+40)+delta), vsize = (fsize+16383) & ~UINT64_C(16383);
            uint64_t vm = read_le64(w+24)+delta, off = read_le64(w+40)+delta;
            memcpy(held+24, &vm, 8);
            memcpy(held+32, &vsize, 8);
            memcpy(held+40, &off, 8);
            memcpy(held+48, &fsize, 8);
            if (nmoves) { /* the lists' segment goes before __LINKEDIT, which must stay last */
                uint32_t head[2] = {0x19, 72};
                uint64_t fields[4] = {list_vm, list_size, list_off, list_size};
                uint32_t prot[4] = {3, 3, 0, 0};
                memset(out, 0, 72);
                memcpy(out, head, 8);
                memcpy(out+8, "__LUNA_OBJC", 11);
                memcpy(out+24, fields, 32);
                memcpy(out+56, prot, 16);
                out += 72; kept++;
            }
        }
        memcpy(out, held, len);
        out += len; w += len; kept++;
    }
    uint32_t info[12] = {0x80000022, 48, (uint32_t)rebase_at, (uint32_t)rebase.n, (uint32_t)bind_at, (uint32_t)bind.n,
                         (uint32_t)(bind_at+bind.n), 0, (uint32_t)(bind_at+bind.n), 0, export_off, export_size};
    memcpy(out, info, sizeof info);
    out += sizeof info; kept++;
    free(old_cmds);
    uint32_t new_size = out-cmds;
    memset(out, 0, end-out > 0 ? end-out : 0);
    memcpy(file+16, &kept, 4);
    memcpy(file+20, &new_size, 4);
    free(rebase.p); free(bind.p);
    *size = total;
    return file;

fail_lists:
    free(lists.p);
    free(moves);
fail_bind:
    free(rebase.p);
    free(bind.p);
invalid:
    free(file);
    *size = 0;
    return NULL;
}

/* Host mode: unpack the IPA once into a per-app directory and publish the
 * bundle and data container directories to the host file layer. */
/* Each installed app holds a link to its vendor UUID. Removing the last
 * installation releases the UUID without a separate vendor database. */
static uint8_t ios_vendor_uuid[16];

static size_t ios_vendor_length(const char *bundle)
{
    const char *last = strrchr(bundle,'.');
    return last && last != bundle ? (size_t)(last-bundle) : strlen(bundle);
}

static int ios_install_vendor_uuid(const char *base, const char *bundle)
{
    int app = open(base,O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (app < 0) return -1;
    int parent = openat(app,"..",O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    DIR *dir = parent >= 0 ? fdopendir(parent) : NULL;
    int result = -1, fd = -1;
    if (!dir) {
        if (parent >= 0) close(parent);
        close(app);
        return -1;
    }
    if (flock(parent,LOCK_EX)) goto done;
    const char *key = ".vendor-uuid";
    fd = openat(app,key,O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0 && errno == ENOENT) {
        size_t length = ios_vendor_length(bundle);
        struct dirent *e;
        while ((e = readdir(dir))) {
            if (!strcmp(e->d_name,bundle) || ios_vendor_length(e->d_name) != length ||
                strncmp(e->d_name,bundle,length)) continue;
            int other = openat(parent,e->d_name,O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
            if (other < 0) continue;
            int linked = linkat(other,key,app,key,0);
            close(other);
            if (!linked) break;
        }
        fd = openat(app,key,O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
        if (fd < 0 && errno == ENOENT) {
            if (getentropy(ios_vendor_uuid,16)) goto done;
            ios_vendor_uuid[6] = (ios_vendor_uuid[6] & 15) | 0x40;
            ios_vendor_uuid[8] = (ios_vendor_uuid[8] & 63) | 0x80;
            const char *tmp = ".vendor-uuid.tmp";
            fd = openat(app,tmp,O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW | O_CLOEXEC,0600);
            if (fd < 0 || write(fd,ios_vendor_uuid,16) != 16 || fsync(fd)) goto done;
            result = renameat(app,tmp,app,key);
            goto done;
        }
    }
    if (fd >= 0 && read(fd,ios_vendor_uuid,16) == 16) result = 0;
done:
    if (fd >= 0) close(fd);
    closedir(dir);
    close(app);
    return result;
}

static int ios_make_parents(char *path, size_t start)
{
    for (char *p = path + start; *p; ++p) {
        if (*p != '/') continue;
        *p = 0;
        int failed = mkdir(path, 0755) && errno != EEXIST;
        *p = '/';
        if (failed) return -1;
    }
    return 0;
}

static int ios_copy_asset(struct zip *archive, size_t index, FILE *out)
{
    int result = luna_archive_copy_at(archive, index, out, ios_needs_fixups);
    if (result != LUNA_ARCHIVE_BUFFER) return result;

    size_t size;
    uint8_t *data = ios_convert_member(luna_archive_read_at(archive, index, &size), &size);
    if (!data) return -1;
    int failed = fwrite(data, 1, size, out) != size;
    free(data);
    return failed;
}

static int ios_host_unpack(struct zip *archive, const char *identifier,
                           const char *member, const uint8_t *image, size_t image_size)
{
    const char *home = getenv("HOME");
    char base[1024], path[2048], marker[1100];
    const char *cache = getenv("XDG_CACHE_HOME");
    int use_cache = cache && cache[0] == '/';
    if (!identifier || !*identifier || strchr(identifier, '/') ||
        luna_streq(identifier, ".") || luna_streq(identifier, "..")) return -1;
    int n = snprintf(base, sizeof base, "%s%s/lunaria/ios/%s",
                     use_cache ? cache : (home ? home : "/tmp"),
                     use_cache ? "" : "/.cache", identifier);
    if (n < 0 || (size_t)n >= sizeof base) return -1;
    snprintf(marker, sizeof marker, "%s/.unpacked", base);
    if (access(marker, F_OK)) {
        if (luna_archive_unique(archive) || ios_make_parents(marker, 1)) return -1;
        const char *previous = "";
        for (size_t i = 0; ; i++) {
            const char *name = luna_archive_name(archive, i);
            if (!name) break;
            if (strncmp(name, "Payload/", 8) || strstr(name, "..")) continue;
            if (snprintf(path, sizeof path, "%s/%s", base, name) >= (int)sizeof path) return -1;
            /* Adjacent assets often share every parent directory. */
            const char *leaf = strrchr(name, '/') + 1;
            if (strncmp(previous, name, (size_t)(leaf - name)) &&
                ios_make_parents(path, (size_t)n + 1)) return -1;
            previous = name;
            if (!*leaf) continue;
            FILE *f = fopen(path, "wb");
            if (!f) return -1;
            /* The launch image has already been checked and converted. */
            int failed = strcmp(name, member) ? ios_copy_asset(archive, i, f)
                : !image || fwrite(image, 1, image_size, f) != image_size;
            if (fclose(f) || failed) {
                unlink(path);
                return -1;
            }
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
    if (ios_install_vendor_uuid(base,identifier)) return -1;
    ios_host_set_dirs(base, data);
    return 0;
}

extern int arm_exec_a64_image_protect(uint64_t, uint64_t, unsigned);
extern uint32_t arm_exec_a64_image_tid(void);
extern void arm_exec_a64_image_yield(int report_run_queue);
extern int arm_exec_a64_image_suspend(uint32_t tid, int resume);
extern int arm_exec_a64_image_registers(uint32_t, uint64_t *, uint64_t *, uint64_t *, uint32_t *);
extern void arm_exec_a64_image_restart(uint32_t, uint64_t, uint64_t, const uint64_t *, uint64_t);
extern void arm_exec_a64_image_wait_port(uint32_t);
extern int arm_exec_a64_image_thread(uint64_t, uint64_t, const uint64_t *, uint64_t);
extern int arm_exec_a64_image_start(uint64_t, uint64_t, int (*)(unsigned, uint64_t *, uint32_t *, uint64_t *),
                                    int (*)(int), uint64_t, const uint8_t *, size_t);

static int ios_bsd_result64(uint64_t *regs, uint32_t *flags, int64_t value)
{
    *flags = (*flags & ~(1u << 29)) | ((uint32_t)(value < 0) << 29);
    regs[0] = value < 0 ? -value : value;
    return 0;
}

/* AppleKeyStore: a software system keybag for the device without a passcode.
 * Class keys derive from an emulated device UID, so keychain keys wrapped in
 * one run unwrap in the next. Selectors are those of libaks. */
static int ios_aks_wrap(int unwrap, uint32_t cls, const uint8_t *in, uint32_t n, uint8_t *out, uint32_t *out_len)
{
    uint8_t key[EVP_MAX_MD_SIZE], seed[32] = "lunaria-aks-uid/class:";
    unsigned klen = 0;
    memcpy(seed+22, &cls, 4);
    if (n < 16 || (n & 7) || EVP_Digest(seed, 26, key, &klen, EVP_sha256(), NULL) != 1) return -1;
    EVP_CIPHER_CTX *ctx = EVP_CIPHER_CTX_new();
    if (!ctx) return -1;
    EVP_CIPHER_CTX_set_flags(ctx, EVP_CIPHER_CTX_FLAG_WRAP_ALLOW);
    int len = 0, tail = 0, ok = 0;
    uint32_t need = unwrap ? n-8 : n+8;
    if (*out_len >= need &&
        (unwrap ? EVP_DecryptInit_ex(ctx, EVP_aes_256_wrap(), NULL, key, NULL)
                : EVP_EncryptInit_ex(ctx, EVP_aes_256_wrap(), NULL, key, NULL)) == 1 &&
        (unwrap ? EVP_DecryptUpdate(ctx, out, &len, in, n)
                : EVP_EncryptUpdate(ctx, out, &len, in, n)) == 1 &&
        (unwrap ? EVP_DecryptFinal_ex(ctx, out+len, &tail)
                : EVP_EncryptFinal_ex(ctx, out+len, &tail)) == 1) {
        *out_len = len+tail;
        ok = 1;
    }
    EVP_CIPHER_CTX_free(ctx);
    return ok ? 0 : -1;
}

static uint32_t ios_keystore_method(uint32_t sel, const uint64_t *sin, unsigned nsin, const uint8_t *in,
                                    uint32_t in_len, uint64_t *sout, unsigned *nsout, uint8_t *out,
                                    uint32_t *out_len)
{
    static uint32_t next_bag = 1;
    const uint32_t bad_argument = 0xe00002c2, unsupported = 0xe00002c7, not_permitted = 0xe00002e2;
    uint32_t cap = *out_len;
    *out_len = 0;
    switch (sel) {
    case 0: *nsout = 0; return 0;                      /* attach client */
    case 2: case 6:                                    /* create / load bag */
        *nsout = 1; sout[0] = ++next_bag; return 0;
    case 4: case 12: case 26: case 27: *nsout = 0; return 0; /* unload / unlock / assertions */
    case 7: *nsout = 1; sout[0] = 6; return 0;         /* keybag_state_no_pin | been_unlocked */
    case 14: *nsout = 1; sout[0] = 0; return 0;        /* device keybag handle */
    case 40: *nsout = 1; sout[0] = 0; return 0;        /* keybag generation */
    case 23:
        if (cap < 16) return bad_argument;
        memcpy(out, "lunaria-keybag!!", 16);
        *out_len = 16; *nsout = 0;
        return 0;
    case 10: case 11:
        if (nsin != 2) return bad_argument;
        *out_len = cap;
        if (ios_aks_wrap(sel == 11, (uint32_t)sin[1], in, in_len, out, out_len)) return sel == 11 ? not_permitted : bad_argument;
        *nsout = sel == 10;
        sout[0] = sin[1];
        return 0;
    }
    return unsupported;
}

/* A service's argv names its guest executable. The app's virtual path and PID
 * are inherited by all services launched for that installation. */
static int ios_process_path(pid_t pid, char *out, size_t cap)
{
    if (pid <= 0) return -3;
    const char *path = NULL;
    char command[PATH_MAX+64];
    if (pid == getpid() && ios_main_member && ios_main_member[0] == '/') {
        path = ios_main_member;
    } else {
        char target[64];
        struct stat self, peer;
        snprintf(target,sizeof target,"/proc/%d/exe",(int)pid);
        if (stat("/proc/self/exe",&self) || stat(target,&peer) ||
            self.st_dev != peer.st_dev || self.st_ino != peer.st_ino) return -3;
        char number[24];
        snprintf(number,sizeof number,"%d",(int)pid);
        const char *app_pid = getenv("LUNARIA_IOS_APP_PID");
        if (app_pid && !strcmp(app_pid,number)) path = getenv("LUNARIA_IOS_APP_EXEC");
        else {
            snprintf(target,sizeof target,"/proc/%d/cmdline",(int)pid);
            int fd = open(target,O_RDONLY | O_CLOEXEC);
            if (fd < 0) return -3;
            ssize_t n = read(fd,command,sizeof command);
            close(fd);
            if (n <= 0 || command[n-1]) return -3;
            const char *arg = command+strlen(command)+1;
            if (arg < command+n && luna_streq(arg, "--ios-xpc-service")) {
                arg += sizeof "--ios-xpc-service";
                if (arg < command+n && *arg == '/') path = arg;
            }
        }
    }
    if (!path) return -3;
    size_t n = strlen(path)+1;
    if (n > cap) return -36;
    memcpy(out,path,n);
    return 0;
}

static const uint8_t *ios_arm64_slice(const uint8_t *, size_t, size_t *);

static uint8_t *ios_peer_entitlements(pid_t pid)
{
    char path[PATH_MAX];
    if (ios_process_path(pid,path,sizeof path)) return NULL;
    int fd = ios_open_path64(path,O_RDONLY);
    if (fd < 0) return NULL;
    struct stat st;
    uint8_t *blob_copy = NULL;
    if (!fstat(fd, &st) && st.st_size > 32) {
        const uint8_t *mapping = mmap(NULL, st.st_size, PROT_READ, MAP_PRIVATE, fd, 0);
        if (mapping != MAP_FAILED) {
            size_t length = 0;
            const uint8_t *file = ios_arm64_slice(mapping,st.st_size,&length);
            uint32_t ncmds = file ? read_le32(file+16) : 0;
            size_t pos = 32;
            for (uint32_t i = 0; !blob_copy && i < ncmds && pos+8 <= length; i++) {
                uint32_t type = read_le32(file+pos), len = read_le32(file+pos+4);
                if (len < 8 || pos+len > length) break;
                if (type == 0x1d && len == 16) {
                    uint32_t off = read_le32(file+pos+8), bytes = read_le32(file+pos+12);
                    if ((uint64_t)off+bytes <= length && bytes >= 12 &&
                        read_be32(file+off) == 0xfade0cc0) {
                        uint32_t count = read_be32(file+off+8);
                        for (uint32_t j = 0; !blob_copy && j < count && j < (bytes-12)/8; j++) {
                            const uint8_t *slot = file+off+12+8*j;
                            uint32_t start = read_be32(slot+4);
                            if (read_be32(slot) != 5 || (uint64_t)start+8 > bytes) continue;
                            const uint8_t *blob = file+off+start;
                            uint32_t size = read_be32(blob+4);
                            if (read_be32(blob) == 0xfade7171 && size >= 8 && (uint64_t)start+size <= bytes) {
                                blob_copy = malloc(size);
                                if (blob_copy) memcpy(blob_copy, blob, size);
                            }
                        }
                    }
                }
                pos += len;
            }
            munmap((void *)mapping, st.st_size);
        }
    }
    close(fd);
    return blob_copy;
}

/* CS_OPS_STATUS: a host-loaded image is a development build (CS_GET_TASK_ALLOW), which is what lets
 * dyld honour DYLD_INSERT_LIBRARIES for host Metal. */
static int ios_csops_status64(uint64_t *regs, uint32_t *flags)
{
    if (regs[2]) {
        uint32_t *status = arm_exec_a64_image_pointer(regs[2], 4, 2);
        if (!status) return ios_bsd_result64(regs, flags, -14);
        *status = getenv("LUNARIA_IOS_CS_NONE") ? 0 : 0x4;
    }
    return ios_bsd_result64(regs, flags, 0);
}

struct ios_process_image64 {
    const uint8_t *header;
    uint64_t slide;
    const char *guest_path;
    const char *host_path;
};
static struct ios_process_image64 ios_images64[2];
static const struct ios_cache *ios_cache64;

static const uint8_t *ios_image_segment64(uint64_t address, const struct ios_process_image64 **owner)
{
    for (unsigned j = 0; j < 2; j++) {
        const struct ios_process_image64 *im = &ios_images64[j];
        if (!im->header) continue;
        const uint8_t *cmd = im->header + 32;
        for (uint32_t k = 0; k < read_le32(im->header+16); k++, cmd += read_le32(cmd+4)) {
            if (read_le32(cmd) != 0x19 || !read_le32(cmd+56)) continue;
            uint64_t base = read_le64(cmd+24) + im->slide, size = read_le64(cmd+32);
            if (address < base || address-base >= size) continue;
            *owner = im;
            return cmd;
        }
    }
    return NULL;
}

static int ios_region_path64(const uint64_t *r)
{
    enum { path_offset = 248, reply_size = 1272 };
    if (r[1] != (uint32_t)getpid()) return -3;
    if (r[5] < reply_size) return -12;
    uint8_t *out = arm_exec_a64_image_pointer(r[4], reply_size, 2);
    if (!out) return -14;
    const struct ios_process_image64 *im;
    const uint8_t *cmd = ios_image_segment64(r[3], &im);
    if (!cmd) return -22;
    uint64_t base = read_le64(cmd+24) + im->slide, size = read_le64(cmd+32);
    size_t n = strlen(im->guest_path) + 1;
    if (n > 1024) return -63;
    struct stat st;
    if (stat(im->host_path, &st)) return -errno;
    memset(out, 0, reply_size);
    ios_region_info(out, base, size, read_le32(cmd+60), read_le32(cmd+56),
                    read_le64(cmd+40), &st);
    memcpy(out+path_offset, im->guest_path, n);
    return reply_size;
}

static int ios_string64(uint64_t addr, char *path, unsigned capacity)
{
    for (unsigned i = 0; i < capacity;) {
        unsigned len = 4096 - ((addr+i) & 4095);
        if (len > capacity-i) len = capacity-i;
        const char *src = arm_exec_a64_image_pointer(addr+i, len, 1);
        if (!src) return -14;
        const char *nul = memchr(src, 0, len);
        if (nul) len = (unsigned)(nul-src)+1;
        memcpy(path+i, src, len);
        if (nul) return 0;
        i += len;
    }
    return -63;
}

static int ios_path64(uint64_t addr, char path[1024])
{
    return ios_string64(addr, path, 1024);
}

static int ios_open_path64(const char *path, int flags)
{
    for (unsigned i = 0; i < ios_stub_count; i++) {
        if (ios_stub_libs[i].fd < 0 || strcmp(path, ios_stub_libs[i].path)) continue;
        char self[64];
        snprintf(self, sizeof self, "/proc/self/fd/%d", ios_stub_libs[i].fd);
        return open(self, (flags & ~O_ACCMODE) | O_RDONLY);
    }
    const char *mounts[] = {ios_host_bundle_virtual(), ios_host_data_virtual()};
    for (unsigned i = 0; i < 2; i++) {
        const char *guest = !strncmp(path, "/private/var/", 13) ? path+8 : path;
        size_t n = strlen(mounts[i]);
        if (strncmp(guest, mounts[i], n) || (guest[n] && guest[n] != '/')) continue;
        char host[PATH_MAX];
        ios_host_path(mounts[i], host, sizeof host);
        int root = open(host, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
        if (root < 0) return -1;
        int fd = ios_open_in_root(root, guest[n] ? guest+n : "/", flags);
        int saved = errno;
        close(root);
        errno = saved;
        return fd;
    }
    return ios_root_open(path, flags);
}

#ifdef __linux__
static int ios_fd_guest_path64(int fd, char path[1024])
{
    char local[PATH_MAX], root[PATH_MAX];
    ssize_t n = ios_fd_path(fd, local, sizeof local);
    if (n < 0) return (int)n;
    const char *mounts[] = {ios_host_data_virtual(), ios_host_bundle_virtual(), ""};
    for (unsigned i = 0; i < sizeof mounts / sizeof *mounts; i++) {
        const char *mount = mounts[i];
        if (*mount) ios_host_path(mount, root, sizeof root);
        else if (ios_fd_path(ios_root_fd, root, sizeof root) < 0) return -2;
        size_t prefix = strlen(root);
        if (!prefix || strncmp(local, root, prefix) || (local[prefix] && local[prefix] != '/')) continue;
        const char *suffix = local + prefix;
        int len = snprintf(path, 1024, "%s%s", mount, *mount || *suffix ? suffix : "/");
        return (unsigned)len < 1024 ? 0 : -63;
    }
    if (strncmp(local, "/dev/", 5)) return -2;
    if (n >= 1024) return -63;
    memcpy(path, local, n+1);
    return 0;
}

/* Expand a relative *at path using the guest directory's virtual mount. */
static int ios_at_path64(int slot, char path[1024])
{
    if (!path[0]) return -2;
    if (path[0] == '/') return 0;
    char dir[1024] = "/";
    if (slot != -2) {
        if ((unsigned)slot >= ios_nofile_default || !ios_fds[slot]) return -9;
        struct stat st;
        int fd = ios_fds[slot]-1;
        if (fstat(fd, &st)) return -errno;
        if (!S_ISDIR(st.st_mode)) return -20;
        int result = ios_fd_guest_path64(fd, dir);
        if (result) return result;
    }
    char absolute[1024];
    int len = snprintf(absolute, sizeof absolute, "%s%s%s", dir, luna_streq(dir, "/") ? "" : "/", path);
    if ((unsigned)len >= sizeof absolute) return -63;
    memcpy(path, absolute, len+1);
    return 0;
}

/* Resolve the parent within the writable mount. mkdirat and unlinkat must
 * operate on the final directory entry itself, including dangling symlinks. */
static int ios_entry_parent64(int slot, char path[1024], char **leaf)
{
    int result = ios_at_path64(slot,path);
    if (result) return result;
    if (!strncmp(path,"/private/var/",13)) path += 8;
    size_t end = strlen(path);
    while (end && path[end-1] == '/') end--;
    if (!end) return -16;
    char *name = path+end;
    while (name > path && name[-1] != '/') name--;
    const char *mount = ios_host_data_virtual();
    if ((end == strlen(mount) && !strncmp(path,mount,end)) ||
        (end == 4 && !strncmp(path,"/var",4))) return -16;
    if (name <= path+1) return -30;
    name[-1] = 0;
    int dir = ios_open_data64(path,O_DIRECTORY | O_PATH,0);
    if (dir < 0) return -ios_errno(errno);
    *leaf = name;
    return dir;
}

static int remove_data_entry(int parent,const char *name)
{
    if (!unlinkat(parent,name,0)) return 0;
    if (errno!=EISDIR && errno!=EPERM) return -ios_errno(errno);
    int fd=openat(parent,name,O_DIRECTORY|O_RDONLY|O_NOFOLLOW|O_CLOEXEC);
    if (fd<0) return -ios_errno(errno);
    DIR *dir=fdopendir(fd);
    if (!dir) { int error=ios_errno(errno); close(fd); return -error; }
    int result=0;
    while (!result) {
        errno=0;
        struct dirent *entry=readdir(dir);
        if (!entry) { result=-ios_errno(errno); break; }
        if (strcmp(entry->d_name,".") && strcmp(entry->d_name,".."))
            result=remove_data_entry(fd,entry->d_name);
    }
    closedir(dir);
    if (!result && unlinkat(parent,name,AT_REMOVEDIR)) result=-ios_errno(errno);
    return result;
}
int ios_write_file(const char *path,const void *bytes,size_t size,int atomic)
{
    char absolute[1024], temp[32], *leaf=NULL;
    if (ios_host_absolute(path,absolute)) return -ios_errno(errno);
    int dir=-1, fd;
    if (atomic) {
        dir=ios_entry_parent64(-2,absolute,&leaf);
        if (dir<0) return dir;
        do {
            snprintf(temp,sizeof temp,".luna-%08x%08x",arc4random(),arc4random());
            fd=openat(dir,temp,O_WRONLY|O_CLOEXEC|O_CREAT|O_EXCL,0666);
        } while (fd<0 && errno==EEXIST);
    } else fd=ios_open_data64(absolute,O_WRONLY|O_CLOEXEC|O_CREAT|O_TRUNC,0666);
    int error=fd<0 ? ios_errno(errno) : 0;
    if (fd>=0) {
        const unsigned char *p=bytes;
        while (size) {
            ssize_t n=write(fd,p,size);
            if (n<0 && errno==EINTR) continue;
            if (n<=0) { error=n ? ios_errno(errno) : 5; break; }
            p+=n; size-=(size_t)n;
        }
        if (close(fd) && !error) error=ios_errno(errno);
        if (atomic) {
            if (!error && renameat(dir,temp,dir,leaf)) error=ios_errno(errno);
            if (error) unlinkat(dir,temp,0);
        }
    }
    if (dir>=0) close(dir);
    return -error;
}

int ios_volume_attributes(const char *path, uint64_t values[5])
{
    char absolute[1024];
    if (ios_host_absolute(path,absolute)) return -ios_errno(errno);
    int fd=ios_open_path64(absolute,O_PATH|O_CLOEXEC);
    if (fd<0) return -ios_errno(errno);
    struct statvfs v;
    struct stat st;
    int error=fstatvfs(fd,&v) || fstat(fd,&st) ? -ios_errno(errno) : 0;
    close(fd);
    if (!error) {
        values[0]=(uint64_t)v.f_frsize*v.f_blocks;
        values[1]=(uint64_t)v.f_frsize*v.f_bavail;
        values[2]=st.st_dev;
        values[3]=v.f_files;
        values[4]=v.f_ffree;
    }
    return error;
}

int ios_remove_item(const char *path)
{
    char absolute[1024], *name;
    if (ios_host_absolute(path,absolute)) return -ios_errno(errno);
    int dir=ios_entry_parent64(-2,absolute,&name);
    if (dir<0) return dir;
    int error=remove_data_entry(dir,name);
    close(dir);
    return error;
}

static int ios_data_entry64(int slot, char path[1024], uint32_t call, mode_t mode)
{
    if (call == 136) {
        int error = ios_at_path64(slot,path);
        if (error) return error;
        /* XNU reports EEXIST for an existing entry before authorizing creation. */
        int existing = ios_open_path64(path,O_PATH | O_NOFOLLOW);
        if (existing >= 0) { close(existing); return -17; }
        if (errno != ENOENT) return -ios_errno(errno);
    }
    char *name;
    int dir = ios_entry_parent64(slot,path,&name);
    if (dir < 0) return dir == -16 && call == 136 ? -17 : dir;
    int rc = call == 136 ? mkdirat(dir,name,mode & 0777) :
                           unlinkat(dir,name,call == 137 ? AT_REMOVEDIR : 0);
    int error = rc ? ios_errno(errno) : 0;
    close(dir);
    return -error;
}

#endif

/* chmod(2) on the application's data volume. */
static int ios_chmod64(char path[1024], mode_t mode)
{
    if (!strncmp(path, "/private/var/", 13)) path += 8;
    const char *mount = ios_host_data_virtual();
    size_t mount_len = strlen(mount);
    if (strncmp(path, mount, mount_len) || (path[mount_len] && path[mount_len] != '/'))
        return ios_data_volume(path) ? -13 : -30;
    int fd = ios_open_data64(path, O_PATH, 0);
    if (fd < 0) return -errno;
    char proc[48];
    snprintf(proc, sizeof proc, "/proc/self/fd/%d", fd);
    int error = chmod(proc, mode & 07777) ? errno : 0;
    close(fd);
    return -error;
}

static int64_t ios_getdirentries64(const uint64_t *r)
{
    uint32_t slot = r[0];
    if (slot >= ios_nofile_default || !ios_fds[slot]) return -9;
    size_t capacity = r[2] > (128u << 20) ? (128u << 20) : r[2];
    uint8_t *out = arm_exec_a64_image_pointer(r[1], capacity, 2);
    void *position = arm_exec_a64_image_pointer(r[3], 8, 2);
    if ((!out && capacity) || !position) return -14;
    int fd = ios_fds[slot]-1;
    off_t start = lseek(fd, 0, SEEK_CUR);
    if (start < 0) return -errno;
    int copy = fcntl(fd, F_DUPFD_CLOEXEC, 0);
    if (copy < 0) return -errno;
    DIR *dir = fdopendir(copy);
    if (!dir) {
        int error = errno == ENOTDIR ? -22 : -errno;
        close(copy);
        return error;
    }
    off_t next = start;
    size_t used = 0;
    int error = 0;
    while (used < capacity) {
        errno = 0;
        const struct dirent *entry = readdir(dir);
        if (!entry) { error = -errno; break; }
        uint16_t len = strlen(entry->d_name);
        uint16_t record = (21 + len + 1 + 7) & ~7u;
        if (record > capacity-used) {
            if (!used) error = -22;
            break;
        }
        next = telldir(dir);
        uint64_t ino = entry->d_ino;
        uint8_t *p = out+used;
        memset(p, 0, record);
        memcpy(p, &ino, 8);
        memcpy(p+8, &next, 8);
        memcpy(p+16, &record, 2);
        memcpy(p+18, &len, 2);
        p[20] = entry->d_type;
        memcpy(p+21, entry->d_name, len);
        used += record;
    }
    closedir(dir);
    if (lseek(fd, next, SEEK_SET) < 0) return -errno;
    if (error) return error;
    memcpy(position, &start, 8);
    return used;
}

/* getattrlistbulk(dirfd, attrlist, buffer, size, options): directory entries with attributes. Each entry is
 * its length, the attribute set actually returned, then the attributes in bit order. The supported
 * ones are name, object type, file ID and data length. */
static int64_t ios_getattrlistbulk64(const uint64_t *r)
{
    uint32_t slot = r[0];
    if (slot >= ios_nofile_default || !ios_fds[slot]) return -9;
    const uint32_t *list = arm_exec_a64_image_pointer(r[1], 24, 1);
    if (!list || (list[0] & 0xffff) != 5) return list ? -22 : -14;
    uint32_t common = list[1], dirattr = list[3], fileattr = list[4];
    const uint32_t common_supported = 0x1 | 0x8 | 0x2000000 | 0x80000000u, file_supported = 0x200;
    if ((common & ~common_supported) && !(r[4] & 8)) { /* FSOPT_PACK_INVAL_ATTRS packs the rest as zeros */ }
    size_t capacity = r[3] > (128u << 20) ? (128u << 20) : r[3];
    uint8_t *out = arm_exec_a64_image_pointer(r[2], capacity, 2);
    if (!out && capacity) return -14;
    int fd = ios_fds[slot]-1;
    off_t start = lseek(fd, 0, SEEK_CUR);
    if (start < 0) return -errno;
    int copy = fcntl(fd, F_DUPFD_CLOEXEC, 0);
    if (copy < 0) return -errno;
    DIR *dir = fdopendir(copy);
    if (!dir) { int error = errno == ENOTDIR ? -20 : -errno; close(copy); return error; }
    off_t next = start;
    size_t used = 0;
    int count = 0, error = 0;
    while (used < capacity) {
        errno = 0;
        const struct dirent *entry = readdir(dir);
        if (!entry) { error = -errno; break; }
        if (luna_streq(entry->d_name, ".") || luna_streq(entry->d_name, "..")) { next = telldir(dir); continue; }
        struct stat st;
        if (fstatat(dirfd(dir), entry->d_name, &st, AT_SYMLINK_NOFOLLOW)) { next = telldir(dir); continue; }
        uint32_t type = S_ISREG(st.st_mode) ? 1 : S_ISDIR(st.st_mode) ? 2 : S_ISLNK(st.st_mode) ? 5 : 0;
        uint8_t record[1024+128] = {0};
        uint32_t *p = (uint32_t *)(record+4);
        uint32_t got_common = common & common_supported & ~0x80000000u;
        uint32_t got_file = type == 1 ? fileattr & file_supported : 0;
        p[0] = got_common | 0x80000000u * 0; /* returned set: common, volume, dir, file, fork */
        p[0] = got_common; p[1] = 0; p[2] = 0; p[3] = got_file; p[4] = 0;
        size_t pos = 4 + 20;
        size_t name_len = strlen(entry->d_name)+1;
        if (common & 0x80000000u) { /* the returned-attributes set is first */ }
        else pos = 4;
        size_t name_ref = 0;
        if (got_common & 0x1) { name_ref = pos; pos += 8; }
        if (got_common & 0x8) { memcpy(record+pos, &type, 4); pos += 4; }
        if (got_common & 0x2000000) { uint64_t id = st.st_ino; memcpy(record+pos, &id, 8); pos += 8; }
        if (got_file & 0x200) { int64_t size = st.st_size; memcpy(record+pos, &size, 8); pos += 8; }
        if (got_common & 0x1) {
            uint32_t reference[2] = {(uint32_t)(pos-name_ref), (uint32_t)name_len};
            memcpy(record+name_ref, reference, 8);
            memcpy(record+pos, entry->d_name, name_len);
            pos += name_len;
        }
        if (getenv("LUNARIA_TRACE_SVC")) fprintf(stderr, "[ios] getattrlistbulk %s type=%u common=%#x file=%#x\n", entry->d_name, type, common, fileattr);
        pos = (pos+7) & ~(size_t)7;
        memcpy(record, &(uint32_t){(uint32_t)pos}, 4);
        (void)dirattr;
        if (pos > capacity-used) { if (!count) error = -22; break; }
        memcpy(out+used, record, pos);
        used += pos;
        count++;
        next = telldir(dir);
    }
    closedir(dir);
    if (lseek(fd, next, SEEK_SET) < 0) return -errno;
    if (error && !count) return error == -22 ? -22 : error;
    return count;
}

static int ios_change_fdguard64(const uint64_t *r)
{
    unsigned slot = r[0], old_attrs = r[2], attrs = r[4];
    uint64_t ids[2] = {0, 0};
    for (unsigned i = 0; i < 2; i++) {
        uint64_t address = r[1+2*i];
        if (!address) continue;
        const void *in = arm_exec_a64_image_pointer(address, 8, 1);
        if (!in) return -14;
        memcpy(&ids[i], in, 8);
    }
    uint32_t requested = 0;
    if (r[5]) {
        const void *in = arm_exec_a64_image_pointer(r[5], 4, 1);
        if (!in) return -14;
        memcpy(&requested, in, 4);
    }
    if (slot >= ios_nofile_default || !ios_fds[slot]) return -9;
    struct ios_fd_guard *g = &ios_fd_guards[slot];
    if (r[5]) {
        void *out = arm_exec_a64_image_pointer(r[5], 4, 2);
        if (!out) return -14;
        uint32_t previous = ios_fd_cloexec[slot] | (g->clofork << 1);
        memcpy(out, &previous, 4);
    }
    if (g->id) {
        if (!r[1] || !old_attrs) return -22;
        if (!ids[0]) return -1;
    } else if (r[1] || old_attrs) return -22;
    if (r[3]) {
        if (!ids[1] || !(attrs & 2) || (attrs & ~31u)) return -22;
    } else if (!g->id || attrs) return -22;
    if (g->id != ids[0] || g->attrs != old_attrs) return -1;
    if (ios_necp_fd[slot]) return -45;
    if (!r[3]) {
        ios_fd_cloexec[slot] = requested & 1;
        g->clofork = (requested >> 1) & 1;
    } else {
        ios_fd_cloexec[slot] = 1;
        if (g->attrs & 1) g->clofork = 0;
        if ((attrs & 1) || (g->id && (requested & 2))) g->clofork = 1;
    }
    g->id = ids[1];
    g->attrs = attrs;
    return 0;
}

/* Darwin sysctl reports the bytes copied and ENOMEM for a short buffer. */
static int ios_sysctl_read64(const uint64_t *regs, const void *data, size_t size)
{
    if (regs[4] || regs[5]) return -1;
    uint8_t *lenp = arm_exec_a64_image_pointer(regs[3], 8, 3);
    if (!lenp) return -14;
    uint64_t len = size;
    if (regs[2]) {
        if (len > read_le64(lenp)) len = read_le64(lenp);
        if (len) {
            void *out = arm_exec_a64_image_pointer(regs[2], len, 2);
            if (!out) return -14;
            memcpy(out, data, len);
        }
    }
    memcpy(lenp, &len, sizeof len);
    return len == size ? 0 : -12;
}

/* The iOS 10 kernel stores its named profiles in one read-only collection.
 * Directory offsets are in 8-byte units. Each profile has two header words
 * and one decision-node index for each of the 137 sandbox operations. */
static struct {
    const uint8_t *data, *operations;
    size_t size;
} ios_sandbox;

static int ios_sandbox_named_profile(const char *name, int install)
{
    int fd=openat(ios_root_fd,"SandboxProfiles",O_RDONLY | O_CLOEXEC);
    if (fd<0) return -errno;
    struct stat st;
    int error=-22;
    if (!fstat(fd,&st) && st.st_size>=12 && st.st_size<=UINT32_MAX) {
        size_t size=(size_t)st.st_size;
        const uint8_t *data=mmap(NULL,size,PROT_READ,MAP_PRIVATE,fd,0);
        if (data!=MAP_FAILED) {
            unsigned count=data[10] | (unsigned)data[11]<<8;
            const size_t stride=2*(2+137);
            if (data[0]==0 && data[1]==0x80 && count<=(size-12)/stride) {
                size_t length=strlen(name)+1;
                error=-2;
                for (unsigned i=0;i<count;i++) {
                    const uint8_t *entry=data+12+i*stride;
                    size_t off=8u*(entry[0] | (unsigned)entry[1]<<8);
                    if (off>size-4) { error=-22; break; }
                    uint32_t n=read_le32(data+off);
                    if (!n || n>size-off-4 || data[off+3+n]) { error=-22; break; }
                    if (n!=length || memcmp(data+off+4,name,n)) continue;
                    if (install) {
                        if (ios_sandbox.data) { error=-1; break; }
                        ios_sandbox.data=data;
                        ios_sandbox.operations=entry+4;
                        ios_sandbox.size=size;
                    }
                    error=0;
                    break;
                }
            }
            if (data!=ios_sandbox.data) munmap((void *)data,size);
        } else error=-errno;
    }
    close(fd);
    return error;
}

/* Follow decision nodes in the installed iOS 10 profile for an operation
 * with a literal string filter. Unknown predicate encodings need evaluation
 * by their own filter and cannot be treated as a negative match. */
static int ios_sandbox_decision(unsigned op, unsigned filter, const char *value)
{
    const uint8_t *entry=ios_sandbox.operations+2*op;
    size_t length=strlen(value);
    for (size_t steps=0; steps<ios_sandbox.size/8; steps++) {
        size_t offset=8u*(entry[0] | (unsigned)entry[1]<<8);
        if (offset>ios_sandbox.size-8) return -22;
        const uint8_t *node=ios_sandbox.data+offset;
        if (node[0]==1) return node[2]&1;
        if (node[0] || node[1]!=filter) return -45;
        offset=8u*(node[2] | (unsigned)node[3]<<8);
        if (offset>ios_sandbox.size-4) return -22;
        const uint8_t *str=ios_sandbox.data+offset+4;
        unsigned bytes=read_le32(str-4);
        if (!bytes || bytes>ios_sandbox.size-offset-4) return -22;
        if (*str<0x40 || *str>=0x80) return -45;
        unsigned n=*str-0x3f;
        if (bytes!=n+5 || memcmp(str+1+n,"\x0f\x00\x0f\x0a",4)) return -45;
        int match=n==length && !memcmp(str+1,value,n);
        entry=node+(match?4:6);
    }
    return -22;
}

static int ios_file_stat64(const uint64_t *regs, int call)
{
    int fd;
    char path[1024] = "";
    int at = call == 470;
    if (call == 339) {
        if (regs[0] >= ios_nofile_default || !ios_fds[regs[0]]) return -9;
        fd = ios_fds[regs[0]]-1;
    } else {
        int error = ios_path64(regs[at], path);
#ifdef __linux__
        if (!error && at) error = ios_at_path64((int32_t)regs[0], path);
#endif
        if (at && (regs[3] & ~0x20u)) return -22;
        if (error) return error;
        fd = ios_open_path64(path, O_PATH | ((call == 340 || (at && (regs[3] & 0x20))) ? O_NOFOLLOW : 0));
        if (fd < 0) return -errno;
    }
    struct stat st;
    int err = fstat(fd, &st) < 0 ? -errno : 0;
#ifdef __linux__
    if (!err && call == 339 && ios_fd_data_volume[regs[0]]) ios_fd_guest_path64(fd,path);
#endif
    if (!err && *path) ios_mobile_owner(path,&st);
    if (call != 339) close(fd);
    if (err) return err;
    uint32_t values[36] = {
        st.st_dev, (uint16_t)st.st_mode | ((uint32_t)(uint16_t)st.st_nlink << 16),
        st.st_ino, (uint64_t)st.st_ino >> 32, st.st_uid, st.st_gid, st.st_rdev, 0,
        st.st_atim.tv_sec, (uint64_t)st.st_atim.tv_sec >> 32, st.st_atim.tv_nsec, 0,
        st.st_mtim.tv_sec, (uint64_t)st.st_mtim.tv_sec >> 32, st.st_mtim.tv_nsec, 0,
        st.st_ctim.tv_sec, (uint64_t)st.st_ctim.tv_sec >> 32, st.st_ctim.tv_nsec, 0,
        [24] = st.st_size, (uint64_t)st.st_size >> 32,
        st.st_blocks, (uint64_t)st.st_blocks >> 32, st.st_blksize
    };
    void *out = arm_exec_a64_image_pointer(regs[1+at], sizeof values, 2);
    if (!out) return -14;
    memcpy(out, values, sizeof values);
    return 0;
}

/* A Mach purgeable object keeps its state across partial unmaps. Track its
 * remaining 16 KiB pages so that reusing an address cannot purge a new mapping. */
struct ios_purgeable {
    struct ios_purgeable *next;
    uint64_t base, end;
    unsigned state, debug_empty;
    unsigned char mapped[];
};
static struct ios_purgeable *ios_purgeables;

static void ios_forget_purgeable(uint64_t start, uint64_t size)
{
    for (struct ios_purgeable **slot = &ios_purgeables; *slot;) {
        struct ios_purgeable *obj = *slot;
        uint64_t lo = start > obj->base ? start : obj->base;
        uint64_t hi = start+size < obj->end ? start+size : obj->end;
        if (lo < hi) {
            size_t pages = (obj->end-obj->base) >> 14;
            memset(obj->mapped + ((lo-obj->base) >> 14), 0, (hi-lo) >> 14);
            if (!memchr(obj->mapped, 1, pages)) {
                *slot = obj->next;
                free(obj);
                continue;
            }
        }
        slot = &obj->next;
    }
}

static void ios_vm_unmap64(uint64_t address, uint64_t size)
{
    ios_forget_purgeable(address, size);
    arm_exec_a64_image_unmap(address, size);
}

static void ios_purge_pages(struct ios_purgeable *obj)
{
    size_t pages = (obj->end-obj->base) >> 14;
    for (size_t i = 0; i < pages;) {
        if (!obj->mapped[i]) { ++i; continue; }
        size_t start = i++;
        while (i < pages && obj->mapped[i]) ++i;
        madvise((void *)(uintptr_t)(obj->base + (start << 14)), (i-start) << 14, MADV_DONTNEED);
    }
    obj->state = 2; /* VM_PURGABLE_EMPTY */
}

static uint32_t ios_vm_purgable_control(uint64_t address, unsigned control, uint32_t *state)
{
    if (control == 2) {
        for (struct ios_purgeable *obj = ios_purgeables; obj; obj = obj->next)
            if (obj->state == 1) ios_purge_pages(obj);
        return 0;
    }
    if (control > 1 || (!control && (*state & ~0x13773u))) return 4;
    if (!arm_exec_a64_image_pointer(address, 1, 0)) return 1;
    if (!arm_exec_a64_image_pointer(address, 1, 2)) return 2;
    for (struct ios_purgeable *obj = ios_purgeables; obj; obj = obj->next) {
        if (address < obj->base || address >= obj->end ||
            !obj->mapped[(address-obj->base) >> 14]) continue;
        unsigned old = obj->state;
        if (old == 3) break;
        if (!control) {
            unsigned next = *state & 3;
            obj->debug_empty |= *state & 0x1000;
            if (next == 1 && (old == 2 || obj->debug_empty)) next = 2;
            if (next == 2) ios_purge_pages(obj);
            else obj->state = next;
        }
        *state = old;
        return 0;
    }
    return 4;
}

static uint32_t ios_vm_allocate64(uint64_t *address, uint64_t size, uint64_t mask,
                                  uint32_t options, uint32_t prot)
{
    mask |= 16383;
    if ((options & 0x00fffffc) || (mask & (mask+1)) || mask == UINT64_MAX || (prot & ~7u))
        return 4;
    if (size > UINT64_MAX-16383) return 1;
    uint64_t hint = *address & ~UINT64_C(16383);
    uint64_t addr = size ? arm_exec_a64_image_allocate(hint, (size+16383) & ~UINT64_C(16383),
                                                       mask, prot, options & 1) : 0;
    if (size && !addr) return 3;
    if (addr && (options & 2)) {
        size_t pages = (size+16383) >> 14;
        struct ios_purgeable *obj = calloc(1, sizeof *obj + pages);
        if (!obj) {
            ios_vm_unmap64(addr, (uint64_t)pages << 14);
            return 3;
        }
        obj->base = addr;
        obj->end = addr + ((uint64_t)pages << 14);
        memset(obj->mapped, 1, pages);
        obj->next = ios_purgeables;
        ios_purgeables = obj;
    }
    *address = addr;
    return 0;
}

/* Numeric properties in an OSSerializeBinary dictionary. References index
 * previously decoded objects, including the dictionary and its symbols. */
static uint32_t ios_surface_create(struct ios_port *client,const uint8_t *p,size_t n,
                                   struct ios_surface **created)
{
    if (n < 8 || read_le32(p) != 0xd3 || (read_le32(p+4)>>24) != 0x81) return 0xe00002c2;
    size_t count = read_le32(p+4)&0xffffff;
    if (count > (n-8)/8) return 0xe00002c2;
    uint64_t *objects = malloc((2*count+1)*sizeof *objects);
    if (!objects) return 0xe00002bd;
    size_t used = 0;
    objects[used++] = UINT64_MAX;
    uint32_t error = 0xe00002c2;
    const uint8_t *end = p+n;
    p += 8;
    struct ios_surface_info info = {.element_width=1,.element_height=1};
    for (size_t i=0;i<count;i++) {
        if (end-p < 4 || p[3] != 8) goto done;
        size_t len = read_le32(p)&0xffffff;
        size_t padded = (len+3)&~(size_t)3;
        p += 4;
        if (!len || padded > (size_t)(end-p) || memchr(p,0,len) != p+len-1) goto done;
        const char *key = (const char *)p;
        objects[used++] = UINT64_MAX;
        p += padded;
        if (end-p < 4) goto done;
        uint32_t tag = read_le32(p)&0x7fffffff;
        p += 4;
        uint64_t v;
        if (tag>>24 == 0xc) {
            unsigned index = tag&0xffffff;
            if (index >= used || objects[index] == UINT64_MAX) goto done;
            v = objects[index];
        } else if (tag>>24 == 4 && (tag&0xffffff) <= 64 && end-p >= 8) {
            v = read_le64(p);
            objects[used++] = v;
            p += 8;
        } else goto done;
        if (v > UINT32_MAX) goto done;
        if (luna_streq(key, "IOSurfaceWidth")) info.width = v;
        else if (luna_streq(key, "IOSurfaceHeight")) info.height = v;
        else if (luna_streq(key, "IOSurfaceBytesPerRow")) info.row = v;
        else if (luna_streq(key, "IOSurfaceBytesPerElement") && v && v <= UINT16_MAX) info.element_bytes = v;
        else if (luna_streq(key, "IOSurfaceElementWidth") && v && v <= UINT8_MAX) info.element_width = v;
        else if (luna_streq(key, "IOSurfaceElementHeight") && v && v <= UINT8_MAX) info.element_height = v;
        else if (luna_streq(key, "IOSurfacePixelFormat")) info.format = v;
        else if (luna_streq(key, "IOSurfaceAllocSize")) info.size = v;
        else if (luna_streq(key, "IOSurfaceOffset")) info.offset = v;
        else if (luna_streq(key, "IOSurfaceCacheMode")) info.cache = v;
        else goto done;
    }
    if (p != end || !info.width || !info.height || !info.element_bytes) goto done;
    uint64_t columns = ((uint64_t)info.width+info.element_width-1)/info.element_width;
    uint64_t row = columns*info.element_bytes;
    if (!info.row) {
        row = (row+63)&~UINT64_C(63);
        if (row > UINT32_MAX) goto done;
        info.row = row;
    }
    if (info.row < row) goto done;
    uint64_t rows = ((uint64_t)info.height+info.element_height-1)/info.element_height;
    uint64_t size = info.offset+rows*info.row;
    if (size > UINT32_MAX || (info.size && info.size < size)) goto done;
    if (!info.size) info.size = size;
    uint64_t rounded = ((uint64_t)info.size+16383)&~UINT64_C(16383);
    error = 0xe00002bd;
    if (rounded > ios_a7_memory_size || ios_last_surface_id == UINT32_MAX) goto done;
    struct ios_surface *surface = calloc(1,sizeof *surface);
    if (!surface) goto done;
    if (ios_vm_allocate64(&info.base,rounded+16384,0,1,3)) { free(surface); goto done; }
    info.shared = info.base+rounded;
    info.id = ++ios_last_surface_id;
    surface->info = info;
    surface->mapped = rounded+16384;
    surface->next = client->surfaces;
    client->surfaces = *created = surface;
    error = 0;
done:
    free(objects);
    return error;
}

static void ios_release_surface(struct ios_surface **slot)
{
    struct ios_surface *s = *slot;
    *slot = s->next;
    ios_vm_unmap64(s->info.base,s->mapped);
    free(s);
}

static int ios_surface_method(struct ios_port *client,uint32_t port,uint8_t *msg,uint64_t *r)
{
    uint32_t selector = read_le32(msg+32), scalars = read_le32(msg+36);
    if (scalars > 1 || r[2] < 84+8*scalars) return -1;
    uint32_t n = read_le32(msg+40+8*scalars);
    const uint8_t *input = msg+44+8*scalars;
    if (r[2] != 84+8*scalars+(uint64_t)n || read_le64(input+n+8) || read_le64(input+n+32)) return -1;
    uint32_t length = selector == 3 ? 4 : selector == 1 || selector >= 14 ? 0 : 0x3c8;
    uint32_t reply[257] = {18u<<8,52+length,0,port,0,2965,0,1,0,length};
    uint32_t error = 0;
    if (r[3] < reply[1]+8) { r[0]=0x10004004; return 0; }
    void *out = arm_exec_a64_image_pointer(r[0],reply[1]+8,2);
    if (!out) { r[0]=0x10004008; return 0; }
    struct ios_surface *surface = NULL;
    if (client->client_closed) error = 0xe00002cd;
    else if (read_le32(input+n+16) < length) error = 0xe00002c2;
    else if (!selector && !scalars) error = ios_surface_create(client,input,n,&surface);
    else if ((selector == 14 || selector == 15) && scalars == 1 && !n) {
        /* IOSurfaceClientIncrementUseCount / DecrementUseCount on a surface ID. */
        struct ios_surface *s = client->surfaces;
        while (s && s->info.id != read_le32(msg+40)) s = s->next;
        if (!s || (selector == 15 && !s->use_count)) error = 0xe00002c2;
        else if (selector == 14 && s->use_count == UINT32_MAX) error = 0xe00002bd;
        else s->use_count += selector == 14 ? 1 : -1;
    }
    else if ((selector == 1 && scalars == 1 && !n) ||
             ((selector == 2 || selector == 3) && !scalars && n == 12)) {
        uint32_t id = selector == 1 ? read_le32(msg+40) : read_le32(input);
        struct ios_surface **slot = &client->surfaces;
        while (*slot && (*slot)->info.id != id) slot = &(*slot)->next;
        if (!*slot) error = 0xe00002c2;
        else if (selector == 1) ios_release_surface(slot);
        else {
            surface = *slot;
            unsigned *locks = read_le32(input+4)&1 ? &surface->readers : &surface->writers;
            if (selector == 2) {
                if (*locks == UINT32_MAX) error = 0xe00002bd;
                else (*locks)++;
            }
            else if (!*locks) error = 0xe00002c2;
            else {
                --*locks;
                if (locks == &surface->writers && !*locks) {
                    void *seed = arm_exec_a64_image_pointer(surface->info.shared+4,4,2);
                    if (!seed) { (*locks)++; error = 0xe00002c2; }
                    else {
                        surface->info.seed++;
                        memcpy(seed,&surface->info.seed,4);
                    }
                }
                reply[10] = surface->info.seed;
            }
        }
    } else return -1;
    if (error) { reply[1]=36; reply[8]=error; reply[9]=0; }
    else if (surface && length == 0x3c8) memcpy(reply+10,&surface->info,sizeof surface->info);
    reply[reply[1]/4+1] = 8;
    memcpy(out,reply,reply[1]+8);
    r[0]=0;
    return 0;
}

static void ios_release_gpu_buffer(struct ios_gpu_buffer **slot)
{
    struct ios_gpu_buffer *buffer = *slot;
    *slot = buffer->next;
    while (buffer && !--buffer->references) {
        struct ios_gpu_buffer *parent = buffer->parent;
        ios_vm_unmap64(buffer->base,buffer->length);
        free(buffer);
        buffer = parent;
    }
}

static uint32_t ios_vm_copy_remap64(uint64_t *target, uint64_t size, uint64_t mask,
                                    uint32_t flags, uint64_t source, uint32_t *cur,
                                    uint32_t *max)
{
    const uint64_t offset = (flags & 0x100000) ? source & 16383 : 0;
    source &= ~UINT64_C(16383);
    if (!size || size > UINT64_MAX-offset-16383) return 4;
    size = (size + offset + 16383) & ~UINT64_C(16383);
    const void *from = arm_exec_a64_image_pointer(source, size, 1);
    if (!from) return arm_exec_a64_image_pointer(source, size, 0) ? 2 : 1;
    *cur = 1;
    for (unsigned bit = 2; bit <= 4; bit <<= 1)
        if (arm_exec_a64_image_pointer(source, size, bit)) *cur |= bit;
    const struct ios_process_image64 *owner;
    const uint8_t *segment = ios_image_segment64(source,&owner);
    *max = segment ? read_le32(segment+56) : 7;
    if (ios_cache64 && ios_cache64->bytes) {
        const uint8_t *m = ios_cache64->bytes + read_le32(ios_cache64->bytes+16);
        for (unsigned i = 0; i < ios_cache64->wide_mappings; i++, m += 32) {
            uint64_t base = read_le64(m), len = read_le64(m+8);
            if (source >= base && source-base < len && size <= len-(source-base)) {
                *max = read_le32(m+24);
                break;
            }
        }
    }
    if ((flags & 0x4000) && !(flags & 1)) ios_vm_unmap64(*target & ~UINT64_C(16383), size);   /* VM_FLAGS_OVERWRITE */
    uint32_t code = ios_vm_allocate64(target,size,mask,flags & ~0x104000u,3);
    if (code) return code;
    void *to = arm_exec_a64_image_pointer(*target,size,2);
    if (to) memcpy(to,from,size);
    if (!to || arm_exec_a64_image_protect(*target,size,*cur)) {
        ios_vm_unmap64(*target,size);
        return 3;
    }
    *target += offset;
    return 0;
}

/* vm_remap for host-implemented libSystem: the emulator has no shared mappings, so a remap copies. */
uint32_t ios_vm_remap_host64(uint64_t *target, uint64_t size, uint64_t mask, uint32_t flags, uint64_t source,
                             uint32_t *cur, uint32_t *max)
{
    return ios_vm_copy_remap64(target, size, mask, flags, source, cur, max);
}

/* Serialized XPC values are four-byte aligned. Container lengths include
 * the count and all children, and exclude the type and length words. */
static size_t ios_xpc_extent(const uint8_t *p, size_t n)
{
    if (n < 4) return 0;
    size_t bytes;
    switch (read_le32(p)) {
    case 0xa000: bytes = 20; break; /* UUID */
    case 0x12000: /* endpoint carried by a Mach port descriptor */
    case 0x1000: bytes = 4; break;
    case 0x2000: bytes = 8; break;
    case 0x3000: case 0x4000: case 0x5000: bytes = 12; break;
    case 0x8000: case 0x9000: case 0xe000: case 0xf000:
        if (n < 8 || read_le32(p+4) > n-8) return 0;
        bytes = 8 + (((size_t)read_le32(p+4)+3) & ~(size_t)3);
        break;
    default: return 0;
    }
    return bytes <= n ? bytes : 0;
}

static const uint8_t *ios_xpc_field(const uint8_t *dict, const char *key)
{
    const uint8_t *end = dict+8+read_le32(dict+4);
    if (end-dict < 12) return NULL;
    const uint8_t *p = dict+12;
    uint32_t count = read_le32(dict+8);
    while (count--) {
        const uint8_t *nul = memchr(p, 0, end-p);
        if (!nul) return NULL;
        size_t padded = ((size_t)(nul-p)+4) & ~(size_t)3;
        if (padded > (size_t)(end-p)) return NULL;
        const char *name = (const char *)p;
        p += padded;
        size_t n = ios_xpc_extent(p, end-p);
        if (!n) return NULL;
        if (!strcmp(key, name)) return p;
        p += n;
    }
    return NULL;
}

/* Foundation's bplist16 encoder puts the absolute offset of the final
 * child byte after each dictionary tag. String counts include a C string's
 * terminator, but count code units for UTF-16 strings. */
struct ios_archive_cursor {
    const uint8_t *base, *p, *end;
};

static int ios_archive_container(struct ios_archive_cursor *c, struct ios_archive_cursor *child, unsigned tag)
{
    if (c->end-c->p < 9 || *c->p != tag) return -1;
    uint64_t last = read_le64(c->p+1);
    if (last < (size_t)(c->p+8-c->base) || last >= (size_t)(c->end-c->base)) return -1;
    *child = (struct ios_archive_cursor){c->base, c->p+9, c->base+last+1};
    c->p = child->end;
    return 0;
}

static int ios_archive_string(struct ios_archive_cursor *c, char *out, size_t capacity)
{
    if (c->p >= c->end) return -1;
    unsigned tag = *c->p++, type = tag >> 4;
    if (type != 6 && type != 7) return -1;
    size_t length = tag & 15;
    if (length == 15) {
        if (c->p >= c->end) return -1;
        unsigned marker = *c->p++;
        if (marker != 0x11 && marker != 0x12 && marker != 0x14 && marker != 0x18) return -1;
        unsigned bytes = marker & 15;
        if ((size_t)(c->end-c->p) < bytes) return -1;
        uint64_t count = 0;
        for (unsigned i = 0; i < bytes; i++) count |= (uint64_t)*c->p++ << (8*i);
        if (count > SIZE_MAX) return -1;
        length = (size_t)count;
    }
    if (type == 7) {
        if (!length || length > capacity || length > (size_t)(c->end-c->p) ||
            memchr(c->p, 0, length) != c->p+length-1) return -1;
        memcpy(out, c->p, length);
        c->p += length;
    } else {
        /* The MobileGestalt question identifier is ASCII in UTF-16LE. */
        if (length >= capacity || length > (size_t)(c->end-c->p)/2) return -1;
        for (size_t i = 0; i < length; i++, c->p += 2) {
            if (!c->p[0] || c->p[0] > 127 || c->p[1]) return -1;
            out[i] = (char)c->p[0];
        }
        out[length] = 0;
    }
    return 0;
}

static int ios_gestalt_question(const uint8_t *msg, size_t size, char *question, size_t capacity)
{
    if (size < 44 || read_le32(msg+24) != 0x58504321 || read_le32(msg+28) != 5 ||
        read_le32(msg+32) != 0xf000 || ios_xpc_extent(msg+32, size-32) != size-32) return -1;
    const uint8_t *root = ios_xpc_field(msg+32, "root");
    if (!root || read_le32(root) != 0x8000 || read_le32(root+4) < 8 ||
        memcmp(root+8, "bplist16", 8)) return -1;
    struct ios_archive_cursor c = {root+8, root+16, root+8+read_le32(root+4)}, outer, inv;
    char key[32], value[128];
    if (ios_archive_container(&c, &outer, 0xd0) || c.p != c.end ||
        ios_archive_string(&outer, key, sizeof key) || strcmp(key, "inv") ||
        ios_archive_container(&outer, &inv, 0xd0) || outer.p != outer.end) return -1;
    int method = 0, argument = 0;
    while (inv.p < inv.end) {
        if (*inv.p == 0xe0) {
            inv.p++;
            if (argument == 0 && ios_archive_string(&inv, question, capacity)) return -1;
            argument++;
        } else {
            if (ios_archive_string(&inv, key, sizeof key) ||
                ios_archive_string(&inv, value, sizeof value)) return -1;
            if (luna_streq(key, "se")) method = luna_streq(value, "getServerAnswerForQuestion:reply:");
        }
    }
    return method && argument == 3 ? 0 : -1;
}

/* Shared system preference domains readable by the 14G60 container profile.
 * These domains permit writes only with the shared-preference.read-write
 * entitlement. The app's own container is a separate preferences store. */
static int ios_public_preference(const char *domain)
{
    static const char *const names[] = {
        "AOSNotification.public.notbackedup", "Accessibility", "AdLib", "ConfigServer",
        "CoreMotion", "EmojiPreferences", "GEO", "InputModePreferences", "LaunchServices",
        "MapKit.internal", "Metal", "MobileAddressBook", "MobileAsset", "NanoRegistry",
        "Preferences", "Sharing", "SpeakSelection", "TTY", "UIKit", "VoiceMemos",
        "VoiceOverTouch", "WebFoundation", "WebUI", "XCTest", "adtracking", "aggregated",
        "appleaccount", "apsd", "assistant.backedup", "assistant.support", "atc",
        "avfoundation", "camera", "carrier", "celestial", "certui", "compass", "coreanimation",
        "coreaudio", "coremedia", "corevideo", "da", "dataaccess.dataaccessd", "demo-settings",
        "gamed", "gamekit", "iapd", "imagent", "imdsmsrecordstore", "imessage",
        "iokit.IOMobileGraphicsFamily", "iqagent", "itdbprep.server", "keyboard", "logging",
        "lookup.shared", "madrid", "managedconfiguration.janitor", "marco",
        "mediaaccessibility", "mediaremote", "messagesbadgecontroller", "mmcs", "mms_override",
        "mobile.SyncMigrator", "mobileme.fmf.assistant", "mobilenotes", "mobileslideshow",
        "mobilestoresettings", "mobiletimer", "mobilevpn", "mt", "nanoprefsyncd",
        "network.eapclient.tls.TrustExceptions", "nike", "opengl", "pairedsync",
        "persistentconnection", "persistentconnection-mcc", "preferences-sounds",
        "preferences.datetime", "preferences.network", "preferences.sounds",
        "softwareupdateservicesd", "telephonyutilities.dialassist", "ubd", "videos",
        "voicemail", "voiceservices", "youtubeframework"
    };
    if (strncmp(domain, "com.apple.", 10)) return 0;
    size_t lo = 0, hi = sizeof names / sizeof *names;
    while (lo < hi) {
        size_t mid = lo + (hi-lo)/2;
        int order = strcmp(domain+10, names[mid]);
        if (!order) return 1;
        if (order < 0) hi = mid;
        else lo = mid+1;
    }
    return 0;
}

static int ios_pref_read(FILE *out, const uint8_t *request)
{
    const uint8_t *op = ios_xpc_field(request, "CFPreferencesOperation");
    const uint8_t *domain = ios_xpc_field(request, "CFPreferencesDomain");
    if (!op || read_le32(op) != 0x3000 || read_le64(op+4) != 1 ||
        !domain || read_le32(domain) != 0x9000) return -1;
    const char *name = (const char *)domain+8;
    uint32_t n = read_le32(domain+4);
    if (n < 2 || memchr(name, 0, n) != name+n-1 || strchr(name, '/')) return -1;
    int global = luna_streq(name, "kCFPreferencesAnyApplication");
    const uint8_t *managed = ios_xpc_field(request, "CFPreferencesIsManaged");
    const uint8_t *host = ios_xpc_field(request, "CFPreferencesIsByHost");
    if ((managed && read_le32(managed) != 0x2000) ||
        (host && read_le32(host) != 0x2000)) return -1;
    int user = ios_xpc_field(request, "CFPreferencesUser") != NULL;
    const char *root = !user ? "" : global ? "/var/mobile" : ios_host_data_virtual();
    char path[PATH_MAX];
    int len = snprintf(path, sizeof path, "%s/Library/%s/%s%s.plist", root,
        managed && read_le32(managed+4) ? "Managed Preferences" : "Preferences",
        host && read_le32(host+4) ? "ByHost/" : "", global ? ".GlobalPreferences" : name);
    if (len < 0 || (size_t)len >= sizeof path) return -1;
    int fd = ios_open_path64(path, O_RDONLY);
    char *data = NULL;
    uint32_t size = 0;
    if (fd >= 0) {
        struct stat st;
        if (!fstat(fd, &st) && st.st_size > 0 && st.st_size <= UINT32_MAX) {
            void *map = mmap(NULL, st.st_size, PROT_READ, MAP_PRIVATE, fd, 0);
            if (map != MAP_FAILED) {
                plist_t plist = NULL;
                plist_from_memory(map, st.st_size, &plist, NULL);
                if (plist && plist_get_node_type(plist) == PLIST_DICT) plist_to_bin(plist, &data, &size);
                plist_free(plist);
                munmap(map, st.st_size);
            }
        }
        close(fd);
        if (!data) return -1;
    } else if (errno != ENOENT && errno != ENOTDIR) return -1;
    if (size > 16384) { plist_mem_free(data); return -1; } /* XPC uses OOL data above 16 KiB. */
    uint32_t padded = (size+3) & ~3u;
    uint32_t header[] = {0xf000, size ? 4+28+8+padded : 4, !!size};
    fwrite(header, sizeof header, 1, out);
    if (size) {
        const char key[28] = "CFPreferencesPropertyList";
        uint32_t data_header[] = {0x8000,size}, zero = 0;
        fwrite(key, sizeof key, 1, out);
        fwrite(data_header, sizeof data_header, 1, out);
        fwrite(data, 1, size, out);
        fwrite(&zero, 1, padded-size, out);
    }
    plist_mem_free(data);
    return ferror(out) ? -1 : 0;
}

static int ios_enqueue_message64(uint32_t reply, const void *bytes, size_t length)
{
    struct ios_queued_message *m = malloc(sizeof *m + length);
    if (!m) return -1;
    m->size = length;
    m->next = NULL;
    m->sender_pid = (uint32_t)getpid();
    m->sender_uid = ios_uid;
    m->sender_gid = ios_gid;
    m->local_rights = 0;
    m->received_right = 0;
    memcpy(m->bytes,bytes,length);
    struct ios_port *port = &ios_ports[(reply >> 8)-1];
    if (port->last) port->last->next = m;
    else port->first = m;
    port->last = m;
    port->queued++;
    ios_wake_receivers(reply);
    return 0;
}

static int ios_last_sender(struct ios_port *p)
{
#ifdef __linux__
    if (p->remote_receiver && p->link && p->link_name) {
        uint32_t token = p->link_name;
        if (send(p->link->fd,&token,sizeof token,MSG_NOSIGNAL) != sizeof token) return -1;
        if ((token & 0x80000006u) == 0x80000004u) ios_port_retire(p);
        return 0;
    }
#endif
    if (!p->no_senders_notify || p->remote_sender || p->send_refs) return 0;
    uint32_t notify = p->no_senders_notify;
    uint32_t words[] = {18u<<8,36,0,notify,0,70,0,1,p->make_send_count};
    if (ios_enqueue_message64(notify,words,sizeof words)) return -1;
    p->no_senders_notify = 0;
    return 0;
}

#ifdef __linux__
/* One sequenced packet carries one Mach message and its voucher attributes.
 * Names are scoped to this connection. The low bit identifies the exporting task. */
struct ios_wire_info { uint32_t pid, bank, priority, voucher_size, uid, gid; };

static int ios_memory_entry_fd(struct ios_port *entry)
{
    if (entry->backing_fd_plus_one) return entry->backing_fd_plus_one-1;
    uint64_t base = entry->memory_base, size = entry->memory_size;
    const void *src = base ? arm_exec_a64_image_pointer(base,size,1) : NULL;
    if (!src) return -1;
    int fd = memfd_create("MachMemoryEntry",MFD_CLOEXEC);
    if (fd < 0) return -1;
    int writable = arm_exec_a64_image_pointer(base,size,2) != NULL;
    unsigned prot = 1 | (writable ? 2 : 0) | (arm_exec_a64_image_pointer(base,size,4) ? 4 : 0);
    if (pwrite(fd,src,size,0) != (ssize_t)size ||
        (writable && !arm_exec_a64_image_mmap(base,size,prot,1,1,fd,0))) {
        close(fd);
        return -1;
    }
    entry->backing_fd_plus_one = fd+1;
    return fd;
}

/* Linux accepts at most 253 SCM_RIGHTS descriptors per packet. */
union ios_rights_control {
    struct cmsghdr align;
    unsigned char bytes[CMSG_SPACE(253*sizeof(int))];
};

static int ios_link_right(struct ios_service_link *link, uint32_t *word, unsigned disp, int commit)
{
    uint32_t name = *word;
    if (!name) return disp ? -1 : 0;
    if ((name & 255) != 3 || !(name >> 8) || (name >> 8) > ios_port_count) return -1;
    struct ios_port *p = &ios_ports[(name>>8)-1];
    if ((p->kind != IOS_RECEIVE && p->kind != IOS_REPLY && p->kind != IOS_SERVICE) ||
        (p->link && p->link != link)) return -1;
    switch (disp) {
    case 16: case 20: case 21:
        if (p->receive_transferred || p->remote_receiver || p->kind == IOS_SERVICE) return -1;
        break;
    case 17: case 18: case 19:
        if (!p->send_refs) return -1;
        break;
    default: return -1;
    }
    /* Guest names are recycled. A packet already in flight must never name a
     * new port at the same guest index after its predecessor was revoked. */
    static uint32_t serial;
    if (!p->link && !p->export_token) {
        if (serial == 0x0fffffffu) return -1;
        p->export_token = 0x40000002u | (++serial << 2);
    }
    uint32_t token = p->link ? p->link_name : (p->export_token | !!link->child);
    if (commit) {
        p->link_name = token;
        p->link = link;
        if (disp == 20) p->make_send_count++;
        if (disp == 17 || disp == 19 || disp == 20) p->remote_sender = 1;
        if (disp == 16) p->receive_transferred = p->remote_receiver = 1;
        if (disp == 17 || disp == 18) p->send_refs--;
    }
    *word = token;
    return 0;
}

static int ios_mapdb_request(const uint8_t *, size_t);

static int ios_link_send(uint8_t *msg, uint32_t size, uint32_t dest)
{
    struct ios_port *p = &ios_ports[(dest>>8)-1];
    struct ios_service_link *link = p->link;
    if (!link) {
        link = ios_start_service(p->service_executable);
        if (!link) return -1;
        p->link = link;
        p->remote_receiver = 1;
    }
    uint32_t bits = read_le32(msg), reply = read_le32(msg+12), voucher = read_le32(msg+16);
    unsigned remote = bits & 255, local = (bits>>8)&255, vr = (bits>>16)&255;
    if ((remote != 19 && remote != 17 && remote != 18) || !p->send_refs ||
        (voucher ? (!ios_is_voucher(voucher) || (vr != 17 && vr != 19)) : vr != 0)) return -1;
    uint32_t count = 0;
    if (bits >> 31) {
        if (size < 28 || (count = read_le32(msg+24)) > (size-28)/12) return -1;
    }
    /* The host installer owns the current IPA's registration. Supply that
     * record to its process; forward all other queries to the guest lsd. */
    if (ios_main_manifest && p->xpc_service && p->xpc_service == ios_mapdb_service &&
        remote == 19 && local == 21 && !count && read_le32(msg+20) == 0x10000000 &&
        !ios_mapdb_request(msg,size)) {
        if (vr == 17) ios_ports[(voucher>>8)-1].send_refs--;
        return 0;
    }
    uint8_t *copy = malloc(size);
    if (!copy) return -1;
    memcpy(copy,msg,size);
    struct ios_wire_info info = {.pid=(uint32_t)getpid(), .uid=ios_uid, .gid=ios_gid};
    struct ios_port *v = voucher ? &ios_ports[(voucher>>8)-1] : NULL;
    if (v) {
        info.bank = v->voucher_bank || v->kind == IOS_DEFAULT_BANK_VOUCHER;
        info.priority = v->voucher_priority;
        info.voucher_size = v->voucher_size;
    }
    struct iovec iov[] = {{&info,sizeof info},{copy,size},{v ? v->voucher_data : NULL,info.voucher_size}};
    struct msghdr packet = {.msg_iov=iov,.msg_iovlen=3};
    union ios_rights_control control;
    int fds[253];
    unsigned nfds = 0;
    struct ios_reply_route *route = NULL;
    if (local == 21) {
        if (!ios_port_is(reply,IOS_RECEIVE) && !ios_port_is(reply,IOS_REPLY)) goto fail;
        route = malloc(sizeof *route);
        if (!route) goto fail;
        route->link = link;
        route->name = reply;
        route->token = ((++ios_reply_serial << 3) | 0x80000004u | !!link->child);
    }
    for (int commit=0; commit<2; commit++) {
        uint32_t token = reply;
        if (route) token = route->token;
        else if (ios_link_right(link,&token,local,commit)) goto fail;
        memcpy(copy+12,&token,4);
        for (uint32_t i=0; i<count; i++) {
            size_t off = 28+12*(size_t)i;
            token = read_le32(msg+off);
            if (!msg[off+11] && (ios_port_is(token,IOS_MEMORY_ENTRY) || ios_port_is(token,IOS_FILEPORT))) {
                struct ios_port *entry = &ios_ports[(token>>8)-1];
                unsigned disp = msg[off+10];
                if (disp != 17 && disp != 19) goto fail;
                if (!commit) {
                    int file = entry->kind == IOS_FILEPORT;
                    if (nfds == 253) goto fail;
                    fds[nfds] = file ? entry->backing_fd_plus_one-1 : ios_memory_entry_fd(entry);
                    if (fds[nfds] < 0) goto fail;
                    uint32_t index = nfds++;
                    uint32_t attr = file ? 0x40000000u | entry->file_data_volume :
                                           0x80000000u | entry->memory_protection;
                    memcpy(copy+off,&index,4);
                    memcpy(copy+off+4,&attr,4);
                } else if (disp == 17) {
                    entry->send_refs--;
                    ios_port_reap(entry);
                }
                continue;
            }
            if (msg[off+10] == 16 && (token>>8) && (token>>8) <= ios_port_count) {
                uint32_t senders = !!ios_ports[(token>>8)-1].send_refs;
                memcpy(copy+off+4,&senders,4);
            }
            if (msg[off+11] || ios_link_right(link,&token,msg[off+10],commit)) goto fail;
            memcpy(copy+off,&token,4);
        }
        memcpy(copy+8,&p->link_name,4);
        if (!commit) {
            if (nfds) {
                packet.msg_control = control.bytes;
                packet.msg_controllen = CMSG_SPACE(nfds*sizeof(int));
                struct cmsghdr *c = CMSG_FIRSTHDR(&packet);
                c->cmsg_level = SOL_SOCKET;
                c->cmsg_type = SCM_RIGHTS;
                c->cmsg_len = CMSG_LEN(nfds*sizeof(int));
                memcpy(CMSG_DATA(c),fds,nfds*sizeof(int));
            }
            if (sendmsg(link->fd,&packet,MSG_NOSIGNAL) < 0) goto fail;
        }
    }
    if (dest == ios_mapdb_service && read_le32(msg+20) == 0x77303074 && count == 2 && size == 52) {
        for (unsigned i = 0; i < count; i++) {
            const uint8_t *d = msg+28+12*i;
            uint32_t name = read_le32(d);
            if (!d[11] && d[10] == 16 && name>>8 && (name>>8) <= ios_port_count)
                ios_ports[(name>>8)-1].xpc_service = dest;
        }
    }
    if (route) {
        route->next = ios_reply_routes;
        ios_reply_routes = route;
    }
    if (remote != 19) p->send_refs--;
    if (remote == 18 && !p->send_refs && (p->link_name & 0x80000006u) == 0x80000004u)
        ios_port_retire(p);
    if (vr == 17) v->send_refs--;
    free(copy);
    return 0;
fail:
    free(route);
    free(copy);
    return -1;
}

static uint32_t ios_link_import(struct ios_service_link *link, uint32_t token, unsigned right)
{
    if (!token) return 0;
    uint32_t name = 0;
    for (uint32_t i=0; i<ios_port_count; i++)
        if (ios_ports[i].link == link && ios_ports[i].link_name == token) { name = ((i+1)<<8)|3; break; }
    if (!name) {
        if ((token & 1) == !!link->child) return 0;
        name = ios_port_acquire(right == 16 ? IOS_RECEIVE : IOS_SERVICE);
        if (!name) return 0;
        struct ios_port *p = &ios_ports[(name>>8)-1];
        p->link = link;
        p->link_name = token;
        p->send_refs = 0;
        p->remote_receiver = right != 16;
    }
    struct ios_port *p = &ios_ports[(name>>8)-1];
    if (right == 16) {
        p->kind = IOS_RECEIVE;
        p->receive_transferred = p->remote_receiver = 0;
    } else p->send_refs++;
    return name;
}

static unsigned ios_received_right(unsigned disp)
{
    return disp == 21 || disp == 18 ? 18 : disp == 16 ? 16 : 17;
}

/* MACH_NOTIFY_DEAD_NAME (72): a registered send right's port has died. */
static void ios_notify_dead_name(uint32_t name)
{
    struct ios_port *p = &ios_ports[(name>>8)-1];
    uint32_t notify = p->dead_name_notify;
    if (!notify || (!ios_port_is(notify, IOS_RECEIVE) && !ios_port_is(notify, IOS_REPLY))) return;
    uint32_t words[] = {18u<<8,36,0,notify,0,72,0,1,name};
    p->dead_name_notify = 0;
    ios_enqueue_message64(notify, words, sizeof words);
}

/* A daemon that exits takes its receive rights with it: ports it served go dead,
 * while launchd keeps its named services and starts the daemon again on demand. */
static void ios_link_closed(struct ios_service_link *link)
{
    for (uint32_t i=0; i<ios_port_count; i++) {
        struct ios_port *p = &ios_ports[i];
        if (p->link != link) continue;
        p->link = NULL;
        int lost_sender = p->remote_sender;
        p->remote_sender = 0;
        if (p->kind == IOS_SERVICE && p->service_executable) continue;
        if (p->remote_receiver || p->receive_transferred) {
            p->kind = p->send_refs ? IOS_DEAD_NAME : IOS_PORT_UNUSED;
            p->remote_receiver = p->receive_transferred = 0;
            ios_wake_receivers(((i+1)<<8)|3);
            if (p->kind == IOS_DEAD_NAME) ios_notify_dead_name(((i+1)<<8)|3);
        } else if (lost_sender) ios_last_sender(p);
    }
    for (struct ios_service_link **l=&ios_links; *l; l=&(*l)->next)
        if (*l == link) { *l = link->next; break; }
    ios_discard_routes(link,0,1);
    close(link->fd);
    waitpid(link->child,NULL,WNOHANG);
    free(link->path);
    free(link);
}

/* A two-word control packet revokes send rights when the peer destroys
 * the receive right. The one-word form releases the last remote sender. */
static void ios_link_revoke(struct ios_port *port)
{
    if (!port->link || port->remote_receiver) return;
    uint32_t revoke[] = {port->link_name,72};
    ssize_t sent;
    do sent = send(port->link->fd,revoke,sizeof revoke,MSG_NOSIGNAL);
    while (sent < 0 && errno == EINTR);
}

static int ios_link_receive(struct ios_service_link *link)
{
    ssize_t length;
    do length = recv(link->fd,NULL,0,MSG_PEEK | MSG_TRUNC | MSG_DONTWAIT);
    while (length < 0 && errno == EINTR);
    if ((length == 0 || (length < 0 && errno == ECONNRESET)) && link->child) { ios_link_closed(link); return 0; }
    if (length == 8) {
        uint32_t revoke[2];
        if (recv(link->fd,revoke,sizeof revoke,0) != sizeof revoke || revoke[1] != 72) return -1;
        for (uint32_t i=0; i<ios_port_count; i++) {
            struct ios_port *p = &ios_ports[i];
            if (p->link != link || p->link_name != revoke[0] || !p->remote_receiver) continue;
            if (p->service_executable) break;
            p->link = NULL;
            p->remote_receiver = p->receive_transferred = p->remote_sender = 0;
            if (!p->send_refs) ios_port_retire(p);
            else {
                p->kind = IOS_DEAD_NAME;
                ios_notify_dead_name(((i+1)<<8)|3);
            }
            break;
        }
        return 0;
    }
    if (length == 4) {
        uint32_t token;
        if (recv(link->fd,&token,4,0) != 4) return -1;
        if ((token & 0x80000006u) == 0x80000004u) {
            /* Dropping an unused send-once right notifies its receive right. */
            struct ios_reply_route **slot = &ios_reply_routes;
            while (*slot && ((*slot)->link != link || (*slot)->token != token))
                slot = &(*slot)->next;
            if (!*slot) return 0; /* receive right already destroyed */
            struct ios_reply_route *route = *slot;
            uint32_t notification[] = {18u<<8,24,0,route->name,0,71};
            *slot = route->next;
            free(route);
            return ios_enqueue_message64(notification[3],notification,sizeof notification);
        }
        for (uint32_t i=0; i<ios_port_count; i++) {
            struct ios_port *p = &ios_ports[i];
            if (p->link != link || p->link_name != token) continue;
            p->remote_sender = 0;
            return p->remote_receiver ? 0 : ios_last_sender(p);
        }
        return 0; /* the receive right may already have been destroyed */
    }
    if (length < (ssize_t)(sizeof(struct ios_wire_info)+24)) return -1;
    void *buffer = malloc(length);
    if (!buffer) return -1;
    int result = -1;
    union ios_rights_control control;
    struct iovec iov = {buffer,length};
    struct msghdr packet = {.msg_iov=&iov,.msg_iovlen=1,.msg_control=control.bytes,.msg_controllen=sizeof control};
    int *fds = NULL;
    unsigned nfds = 0;
    ssize_t received = recvmsg(link->fd,&packet,MSG_CMSG_CLOEXEC);
    if (received < 0) goto done;
    struct cmsghdr *c = CMSG_FIRSTHDR(&packet);
    if (c && c->cmsg_level == SOL_SOCKET && c->cmsg_type == SCM_RIGHTS) {
        nfds = (c->cmsg_len-CMSG_LEN(0))/sizeof(int);
        fds = (int *)CMSG_DATA(c);
    }
    if (received != length || (packet.msg_flags & MSG_CTRUNC)) goto done;
    struct ios_wire_info *info = buffer;
    uint8_t *msg = (uint8_t *)(info+1);
    uint32_t size = read_le32(msg+4), bits = read_le32(msg), token = read_le32(msg+8);
    if (size < 24 || sizeof *info+(uint64_t)size+info->voucher_size != (uint64_t)length) goto done;
    uint32_t dest = 0;
    if ((token & 0x80000006u) == 0x80000004u && (bits & 255) == 18) {
        struct ios_reply_route **slot = &ios_reply_routes;
        while (*slot && ((*slot)->link != link || (*slot)->token != token)) slot = &(*slot)->next;
        if (!*slot) goto done;
        struct ios_reply_route *route = *slot;
        dest = route->name;
        *slot = route->next;
        free(route);
    }
    for (uint32_t i=0; !dest && i<ios_port_count; i++)
        if (ios_ports[i].link == link && ios_ports[i].link_name == token && !ios_ports[i].remote_receiver) {
            dest = ((i+1)<<8)|3;
            break;
        }
    /* launchd owns each declared receive right until its job checks in.
     * Messages sent during startup are already queued on that same port. */
    if (!dest && !link->child && ios_main_member && ios_daemon_ordinals) {
        plist_dict_iter iter = NULL;
        plist_dict_new_iter(ios_daemon_ordinals,&iter);
        char *name;
        plist_t value;
        while (plist_dict_next_item(ios_daemon_ordinals,iter,&name,&value), name) {
            uint64_t ordinal = 0;
            plist_get_uint_val(value,&ordinal);
            const char *program = plist_get_string_ptr(plist_dict_get_item(ios_daemon_paths,name),NULL);
            plist_mem_free(name);
            if (ordinal != token || !program || strcmp(program,ios_main_member)) continue;
            dest = ios_port_acquire(IOS_RECEIVE);
            if (dest) {
                struct ios_port *listener = &ios_ports[(dest>>8)-1];
                listener->send_refs = 0;
                listener->link = link;
                listener->link_name = token;
            }
            break;
        }
        plist_mem_free(iter);
    }
    if (!dest) {
        /* A queued send can cross the receive-right revocation in flight.
         * A message without transferred rights has no remaining owners. */
        if (!(bits & 0x8000ff00u) && !nfds) result = 0;
        goto done;
    }
    unsigned local = (bits>>8)&255;
    uint32_t reply = ios_link_import(link,read_le32(msg+12),ios_received_right(local));
    if (local && !reply) goto done;
    if (bits>>31) {
        if (size < 28 || read_le32(msg+24) > (size-28)/12) goto done;
        for (uint32_t i=0; i<read_le32(msg+24); i++) {
            uint8_t *d = msg+28+12*(size_t)i;
            if (d[11]) goto done;
            unsigned disp = ios_received_right(d[10]);
            uint32_t name, attr = read_le32(d+4);
            if (attr & 0x80000000u) {
                uint32_t index = read_le32(d);
                struct stat st;
                if (index >= nfds || fds[index] < 0 || disp != 17 || (attr & 0x7ffffff8u) ||
                    fstat(fds[index],&st) || !S_ISREG(st.st_mode)) goto done;
                name = ios_port_acquire(IOS_MEMORY_ENTRY);
                if (!name) goto done;
                struct ios_port *entry = &ios_ports[(name>>8)-1];
                entry->backing_fd_plus_one = fds[index]+1;
                entry->memory_size = st.st_size;
                entry->memory_protection = attr & 7;
                fds[index] = -1;
            } else if ((attr & ~1u) == 0x40000000u) {
                uint32_t index = read_le32(d);
                if (index >= nfds || fds[index] < 0 || disp != 17) goto done;
                name = ios_port_acquire(IOS_FILEPORT);
                if (!name) goto done;
                struct ios_port *entry = &ios_ports[(name>>8)-1];
                entry->backing_fd_plus_one = fds[index]+1;
                entry->file_data_volume = attr & 1;
                fds[index] = -1;
            } else name = ios_link_import(link,read_le32(d),disp);
            if (!name) goto done;
            if (disp == 16) ios_ports[(name>>8)-1].remote_sender = !!read_le32(d+4);
            memset(d+4,0,4);
            memcpy(d,&name,4);
            d[10] = disp;
        }
    }
    uint32_t voucher = 0;
    if (read_le32(msg+16)) {
        voucher = ios_port_acquire(IOS_DATA_VOUCHER);
        if (!voucher) goto done;
        struct ios_port *v = &ios_ports[(voucher>>8)-1];
        if (info->voucher_size) {
            v->voucher_data = malloc(info->voucher_size);
            if (!v->voucher_data) goto done;
            memcpy(v->voucher_data,msg+size,info->voucher_size);
        }
        v->voucher_size = info->voucher_size;
        v->voucher_priority = info->priority;
        v->voucher_bank = info->bank;
    }
    bits = (bits & 0x80000000) | (ios_received_right(bits&255)<<8) |
           (local ? ios_received_right(local) : 0) | (voucher ? 17u<<16 : 0);
    memcpy(msg,&bits,4);
    memcpy(msg+8,&reply,4);
    memcpy(msg+12,&dest,4);
    memcpy(msg+16,&voucher,4);
    result = ios_enqueue_message64(dest,msg,size);
    if (!result) {
        struct ios_queued_message *m = ios_ports[(dest>>8)-1].last;
        m->sender_pid = info->pid;
        m->sender_uid = info->uid;
        m->sender_gid = info->gid;
    }
done:
    if (result && received >= (ssize_t)(sizeof(struct ios_wire_info)+24)) {
        const uint8_t *header = (const uint8_t *)buffer + sizeof(struct ios_wire_info);
        fprintf(stderr,"[ios] rejected Mach packet id=%u token=%#x bits=%#x size=%u fds=%u\n",
                read_le32(header+20),read_le32(header+8),read_le32(header),read_le32(header+4),nfds);
    }
    for (unsigned i=0; i<nfds; i++) if (fds[i] >= 0) close(fds[i]);
    free(buffer);
    return result;
}
#endif

/* Keys and string payloads in XPC version 5 use NUL-terminated,
 * four-byte-aligned storage. The caller sizes the buffer for its schema. */
static uint32_t *ios_xpc_put_text(uint32_t *out, const char *text)
{
    size_t n = strlen(text)+1;
    memcpy(out, text, n);
    return out+(n+3)/4;
}

static uint32_t *ios_xpc_put_string(uint32_t *out, const char *key, const char *value)
{
    out = ios_xpc_put_text(out,key);
    *out++ = 0x9000;
    *out++ = strlen(value)+1;
    return ios_xpc_put_text(out,value);
}

/* launch_msg(GetJobs) returns a dictionary keyed by launchd job label. */
static int ios_get_jobs(uint32_t port)
{
    if (!ios_services && ios_load_services(NULL)) return -1;
    size_t words = 17;
    plist_dict_iter it = NULL;
    plist_dict_new_iter(ios_jobs,&it);
    char *label;
    plist_t value;
    for (;;) {
        plist_dict_next_item(ios_jobs,it,&label,&value);
        if (!label) break;
        const char *path = plist_get_string_ptr(value,NULL);
        words += 20 + 2*((strlen(label)+4)/4) + (strlen(path)+4)/4;
        plist_mem_free(label);
    }
    plist_mem_free(it);
    if (words > UINT32_MAX/4) return -1;
    uint32_t *m = calloc(words,sizeof *m);
    if (!m) return -1;
    uint32_t header[] = {18u<<8,0,0,port,0,0x20000000,0x58504321,5,0xf000,0,1};
    memcpy(m,header,sizeof header);
    uint32_t *jobs = ios_xpc_put_text(m+11,"response");
    jobs[0] = 0xf000;
    jobs[2] = plist_dict_get_size(ios_jobs);
    uint32_t *w = jobs+3;
    plist_dict_new_iter(ios_jobs,&it);
    for (;;) {
        plist_dict_next_item(ios_jobs,it,&label,&value);
        if (!label) break;
        const char *path = plist_get_string_ptr(value,NULL);
        uint32_t *job = ios_xpc_put_text(w,label);
        job[0] = 0xf000;
        job[2] = 2;
        w = ios_xpc_put_string(job+3,"Label",label);
        w = ios_xpc_put_string(w,"Program",path);
        pid_t pid = ios_main_member && !strcmp(path,ios_main_member) ? getpid() : 0;
#ifdef __linux__
        for (struct ios_service_link *l=ios_links; !pid && l; l=l->next)
            if (l->path && !strcmp(l->path,path)) pid = l->child;
#endif
        if (pid) {
            w = ios_xpc_put_text(w,"PID");
            *w++ = 0x3000;
            *w++ = pid;
            *w++ = 0;
            job[2]++;
        }
        job[1] = (w-job-2)*4;
        plist_mem_free(label);
    }
    plist_mem_free(it);
    jobs[1] = (w-jobs-2)*4;
    m[9] = (w-m-10)*4;
    m[1] = (w-m)*4;
    int result = ios_enqueue_message64(port,m,m[1]);
    free(m);
    if (!result) {
        struct ios_queued_message *reply = ios_ports[(port>>8)-1].last;
        reply->sender_pid = 1;
        reply->sender_uid = reply->sender_gid = 0;
    }
    return result;
}

/* BSSettings encodes a property-list entry as [setting, value, true]. */
static uint32_t *ios_scene_entry(uint32_t *entry, uint32_t number, const char *text, int64_t integer)
{
    entry[0] = 0xe000; entry[2] = 3;
    uint32_t *p = entry+3;
    *p++ = 0x4000; *p++ = number; *p++ = 0;
    if (text) {
        *p++ = 0x9000;
        *p++ = strlen(text)+1;
        p = ios_xpc_put_text(p,text);
    } else {
        *p++ = 0x3000;
        memcpy(p,&integer,sizeof integer);
        p += 2;
    }
    *p++ = 0x2000; *p++ = 1;
    entry[1] = (p-entry-2)*4;
    return p;
}

/* FBSSceneSettings archives its frame as an NSValue (CGRect). */
static uint32_t *ios_scene_frame(uint32_t *entry)
{
    struct ios_panel_extent panel = ios_panel_pixels();
    char rect[96];
    snprintf(rect, sizeof rect, "{{0, 0}, {%g, %g}}", panel.width / 2.0, panel.height / 2.0);
    plist_t archive = plist_new_dict(), objects = plist_new_array(), value = plist_new_dict();
    plist_t cls = plist_new_dict(), classes = plist_new_array(), top = plist_new_dict();
    plist_dict_set_item(archive, "$version", plist_new_uint(100000));
    plist_dict_set_item(archive, "$archiver", plist_new_string("NSKeyedArchiver"));
    plist_dict_set_item(archive, "$top", top);
    plist_dict_set_item(top, "root", plist_new_uid(1));
    plist_dict_set_item(archive, "$objects", objects);
    plist_array_append_item(objects, plist_new_string("$null"));
    plist_array_append_item(objects, value);
    plist_dict_set_item(value, "NS.rectval", plist_new_uid(2));
    plist_dict_set_item(value, "$class", plist_new_uid(3));
    plist_dict_set_item(value, "NS.special", plist_new_uint(3));
    plist_array_append_item(objects, plist_new_string(rect));
    plist_array_append_item(objects, cls);
    plist_dict_set_item(cls, "$classname", plist_new_string("NSValue"));
    plist_dict_set_item(cls, "$classes", classes);
    plist_array_append_item(classes, plist_new_string("NSValue"));
    plist_array_append_item(classes, plist_new_string("NSObject"));
    char *bytes = NULL;
    uint32_t length = 0;
    plist_to_bin(archive, &bytes, &length);
    plist_free(archive);
    if (!bytes) return entry;
    entry[0] = 0xe000; entry[2] = 3;
    entry[3] = 0x4000; entry[4] = 2; entry[5] = 0;
    entry[6] = 0x8000; entry[7] = length;
    memcpy(entry+8, bytes, length);
    plist_mem_free(bytes);
    uint32_t *p = entry+8+(length+3)/4;
    *p++ = 0x2000; *p++ = 0;
    entry[1] = (p-entry-2)*4;
    return p;
}

static uint32_t *ios_scene_setting(uint32_t *p, const char *key, uint32_t number,
                                   const char *text, int64_t integer, unsigned orientation)
{
    uint32_t *settings = ios_xpc_put_text(p,key);
    settings[0] = 0xf000; settings[2] = 2;
    p = ios_xpc_put_string(settings+3,"bs_encodedObjectClassName","BSSettings");
    uint32_t *objects = ios_xpc_put_text(p,"objects");
    objects[0] = 0xe000; objects[2] = orientation ? 2 : 1;
    p = ios_scene_entry(objects+3,number,text,integer);
    if (orientation) {
        p = ios_scene_entry(p,4,NULL,orientation);
        uint32_t *end = ios_scene_frame(p);
        if (end != p) objects[2]++;
        p = end;
    }
    objects[1] = (p-objects-2)*4;
    settings[1] = (p-settings-2)*4;
    return p;
}

static uint32_t ios_springboard_pid(void)
{
    uint32_t pid = 3;
    while (pid == (uint32_t)getpid() || pid == ios_notify_pid()) pid++;
    return pid;
}

/* FBWorkspaceServer sends create-scene (message 5) over the client
 * connection. The reply right belongs to the server, not the application. */
static int ios_frontboard_create_scene(uint32_t peer, const uint8_t *handle)
{
    const uint8_t *bundle = ios_xpc_field(handle,"bundleID");
    if (!ios_port_is(peer, IOS_RECEIVE) || !bundle || read_le32(bundle) != 0x9000) return -1;
    size_t length = read_le32(bundle+4);
    if (!length || memchr(bundle+8,0,length) != bundle+8+length-1) return -1;
    uint32_t *words = calloc(1,2048+length);
    if (!words) return -1;
    uint32_t *p = words+11;
    words[0] = (17u<<8) | 18;
    words[3] = peer;
    words[5] = 0x10000000;
    words[6] = 0x58504321;
    words[7] = 5;
    words[8] = 0xf000;
    words[10] = 2;
    p = ios_xpc_put_text(p,"message");
    *p++ = 0x3000;
    *p++ = 5;
    *p++ = 0;
    uint32_t *event = ios_xpc_put_text(p,"event");
    event[0] = 0xf000;
    event[2] = 7;
    p = ios_xpc_put_string(event+3,"bs_encodedObjectClassName","FBSWorkspaceCreateSceneEvent");
    p = ios_xpc_put_string(p,"sceneID",(const char *)bundle+8);
    p = ios_xpc_put_string(p,"specClass","UIApplicationSceneSpecification");
    const char *keys[] = {"settings","clientSettings"};
    const char *diffs[] = {"FBSSceneSettingsDiff","FBSSceneClientSettingsDiff"};
    const char *classes[] = {"UIApplicationSceneSettings","UIApplicationSceneClientSettings"};
    for (unsigned i = 0; i < 2; i++) {
        uint32_t *diff = ios_xpc_put_text(p,keys[i]);
        diff[0] = 0xf000;
        diff[2] = 3;
        p = ios_xpc_put_string(diff+3,"bs_encodedObjectClassName",diffs[i]);
        p = ios_xpc_put_string(p,"settingsClass",classes[i]);
        p = ios_scene_setting(p,"changes",1,classes[i],0,i ? 0 : ios_uikit_orientation());
        diff[1] = (p-diff-2)*4;
    }
    uint32_t *transition = ios_xpc_put_text(p,"transitionContext");
    transition[0] = 0xf000; transition[2] = 2;
    p = ios_xpc_put_string(transition+3,"bs_encodedObjectClassName","UIApplicationSceneTransitionContext");
    p = ios_scene_setting(p,"otherSettings",6,NULL,1,0);
    transition[1] = (p-transition-2)*4;
    uint32_t *display = ios_xpc_put_text(p,"display");
    display[0] = 0xf000;
    display[2] = 5;
    p = ios_xpc_put_string(display+3,"bs_encodedObjectClassName","FBSDisplay");
    p = ios_xpc_put_string(p,"uniqueId","LCD");
    p = ios_xpc_put_text(p,"displayID");
    *p++ = 0x4000; *p++ = 1; *p++ = 0;
    p = ios_xpc_put_text(p,"scale");
    double scale = 2;
    *p++ = 0x5000;
    memcpy(p,&scale,8); p += 2;
    p = ios_xpc_put_text(p,"refBounds");
    *p++ = 0xe000; *p++ = 52; *p++ = 4;
    /* FBSDisplay reference bounds use the panel's fixed coordinate space.
     * UIKit rotates this rectangle for the interface orientation. */
    struct ios_panel_extent panel = ios_panel_pixels();
    double bounds[] = {0,0,panel.width/scale,panel.height/scale};
    for (unsigned i = 0; i < 4; i++) {
        *p++ = 0x5000;
        memcpy(p,&bounds[i],8);
        p += 2;
    }
    display[1] = (p-display-2)*4;
    event[1] = (p-event-2)*4;
    words[1] = (p-words)*4;
    words[9] = words[1]-40;
    words[2] = ios_port_acquire(IOS_REPLY);
    int result = words[2] ? ios_enqueue_message64(peer,words,words[1]) : -1;
    if (!result) {
        ios_ports[(peer>>8)-1].last->sender_pid = ios_springboard_pid();
        ios_ports[(words[2]>>8)-1].xpc_service = ios_workspace_service;
        /* FBWorkspaceServer ends a batch with message 3 and no event. */
        words[0] = 17u<<8;
        words[2] = 0;
        words[10] = 1;
        p = ios_xpc_put_text(words+11,"message");
        p[1] = 3;
        words[1] = (p+3-words)*4;
        words[9] = words[1]-40;
        result = ios_enqueue_message64(peer,words,words[1]);
        if (!result) ios_ports[(peer>>8)-1].last->sender_pid = ios_springboard_pid();
    }
    free(words);
    return result;
}

/* Keep settings indexed by their numeric BSSettings key. Values remain in
 * XPC form so UIKit-specific value types survive a subsequent update. */
static int ios_scene_apply_changes(plist_t values, const uint8_t *diff)
{
    const uint8_t *changes = ios_xpc_field(diff,"changes");
    if (!changes || read_le32(changes) != 0xf000) return -1;
    const uint8_t *objects = ios_xpc_field(changes,"objects");
    if (!objects) return 0;
    if (read_le32(objects) != 0xe000 || read_le32(objects+4) < 4) return -1;
    const uint8_t *end = objects+8+read_le32(objects+4), *entry = objects+12;
    for (uint32_t i = 0; i < read_le32(objects+8); i++) {
        size_t bytes = ios_xpc_extent(entry,end-entry);
        if (bytes < 28 || read_le32(entry) != 0xe000 || read_le32(entry+8) < 2 ||
            read_le32(entry+12) != 0x4000) return -1;
        const uint8_t *value = entry+24;
        size_t length = ios_xpc_extent(value,bytes-24);
        if (!length) return -1;
        char key[24];
        snprintf(key,sizeof key,"%llu",(unsigned long long)read_le64(entry+16));
        plist_dict_set_item(values,key,plist_new_data((const char *)value,length));
        entry += bytes;
    }
    return entry == end ? 0 : -1;
}

struct ios_exception_action { uint32_t port, behavior, flavor; };
static struct ios_exception_action ios_task_actions[14];

/* iOS 10 MIG uses 32 inline port descriptors, followed by the packed
 * mask, behavior and flavor arrays. Only the scalar arrays vary in size. */
static unsigned ios_exception_reply(uint32_t *out, uint32_t reply_port, uint32_t id, uint32_t mask)
{
    uint32_t groups[14] = {0};
    unsigned first[14], count = 0;
    for (unsigned i = 1; i < 14; i++) {
        if (!(mask & (1u << i))) continue;
        unsigned j = 0;
        while (j < count && memcmp(&ios_task_actions[first[j]], &ios_task_actions[i],
                                    sizeof ios_task_actions[i])) j++;
        if (j == count) first[count++] = i;
        groups[j] |= 1u << i;
    }
    out[0] = 0x80001200;
    out[1] = 424 + 12*count;
    out[3] = reply_port;
    out[5] = id+100;
    out[6] = 32;
    out[104] = 1;
    out[105] = count;
    for (unsigned j = 0; j < 32; j++) out[9+3*j] = 17u << 16;
    for (unsigned j = 0; j < count; j++) {
        struct ios_exception_action a = ios_task_actions[first[j]];
        out[7+3*j] = a.port;
        out[106+j] = groups[j];
        out[106+count+j] = a.behavior;
        out[106+2*count+j] = a.flavor;
    }
    return out[1];
}

static int ios_frontboard_scene_event(const uint8_t *msg, size_t size)
{
    uint32_t reply = read_le32(msg+12), voucher = read_le32(msg+16);
    if (size < 44 || !ios_port_is(reply, IOS_RECEIVE) ||
        (voucher && !ios_is_voucher(voucher)) ||
        read_le32(msg+24) != 0x58504321 || read_le32(msg+28) != 5 ||
        read_le32(msg+32) != 0xf000 || ios_xpc_extent(msg+32,size-32) != size-32) return -1;
    const uint8_t *op = ios_xpc_field(msg+32,"message"), *event = ios_xpc_field(msg+32,"event");
    if (!op || read_le32(op) != 0x3000 || !event || read_le32(event) != 0xf000) return -1;
    uint64_t operation = read_le64(op+4);
    const uint8_t *scene = ios_xpc_field(event,"sceneID");
    if (!scene || read_le32(scene) != 0x9000 || !read_le32(scene+4) ||
        memchr(scene+8,0,read_le32(scene+4)) != scene+7+read_le32(scene+4)) return -1;
    uint32_t notification[] = {18u<<8,24,0,reply,0,71};
    if (operation == 14) {
        struct ios_port *workspace = &ios_ports[(read_le32(msg+8)>>8)-1];
        const uint8_t *diff = ios_xpc_field(event,"clientSettings");
        /* A transition can carry context without changing any client settings. */
        if (!diff) {
            const uint8_t *context = ios_xpc_field(event,"transitionContext");
            if (!context || read_le32(context) != 0xf000 ||
                ios_enqueue_message64(reply,notification,sizeof notification)) return -1;
            if (voucher && msg[2] == 17) ios_ports[(voucher>>8)-1].send_refs--;
            return 0;
        }
        if (read_le32(diff) != 0xf000) return -1;
        const uint8_t *other = ios_xpc_field(diff,"otherDiff");
        plist_t main = workspace->scene_settings ? plist_copy(workspace->scene_settings) : plist_new_dict();
        plist_t extra = workspace->scene_other_settings ? plist_copy(workspace->scene_other_settings) : plist_new_dict();
        if (!main || !extra || ios_scene_apply_changes(main,diff) ||
            (other && (read_le32(other) != 0xf000 || ios_scene_apply_changes(extra,other))) ||
            ios_enqueue_message64(reply,notification,sizeof notification)) {
            plist_free(main);
            plist_free(extra);
            return -1;
        }
        plist_free(workspace->scene_settings);
        plist_free(workspace->scene_other_settings);
        workspace->scene_settings = main;
        workspace->scene_other_settings = extra;
        if (voucher && msg[2] == 17) ios_ports[(voucher>>8)-1].send_refs--;
        return 0;
    }
    if (operation < 11 || operation > 13) return -1;
    const uint8_t *layer = ios_xpc_field(event,"layer");
    if (!layer || read_le32(layer) != 0xf000) return -1;
    const uint8_t *context = ios_xpc_field(layer,"contextId"), *level = ios_xpc_field(layer,"level");
    const uint8_t *alignment = ios_xpc_field(layer,"alignment");
    if (!context || read_le32(context) != 0x4000 || !level || read_le32(level) != 0x5000 ||
        !alignment || read_le32(alignment) != 0x3000) return -1;
    uint64_t id = read_le64(context+4);
    if (!id || id > ios_port_count || ios_ports[id-1].kind != IOS_RENDER_CLIENT) return -1;
    struct ios_port *client = &ios_ports[id-1];
    char *attached = operation == 13 ? NULL : strdup((const char *)scene+8);
    if (operation != 13 && !attached) return -1;
    /* Layer notifications are one-way. Releasing the unused reply right
     * delivers MACH_NOTIFY_SEND_ONCE to libxpc. */
    if (ios_enqueue_message64(reply,notification,sizeof notification)) {
        free(attached);
        return -1;
    }
    free(client->render_scene);
    client->render_scene = attached;
    memcpy(&client->render_level,level+4,8);
    client->render_alignment = (int64_t)read_le64(alignment+4);
    if (voucher && msg[2] == 17) ios_ports[(voucher>>8)-1].send_refs--;
    return 0;
}

static int ios_frontboard_connect(const uint8_t *msg, size_t size, int facility)
{
    uint32_t reply = read_le32(msg+12);
    if (size < 60 || read_le32(msg+24) != 1 || msg[38] != 17 || msg[39] ||
        !ios_port_is(read_le32(msg+28), IOS_TASK_NAME) || !ios_port_is(reply, IOS_RECEIVE) ||
        read_le32(msg+40) != 0x58504321 || read_le32(msg+44) != 5 ||
        read_le32(msg+48) != 0xf000 || ios_xpc_extent(msg+48,size-48) != size-48) return -1;
    const uint8_t *event = facility ? msg+48 : ios_xpc_field(msg+48,"event");
    if (!event || read_le32(event) != 0xf000) return -1;
    const char class_key[] = "bs_encodedObjectClassName";
    const char connect[] = "FBSWorkspaceConnectEvent";
    if (facility) {
        const char proxy[] = "com.apple.frontboardservices.system-app-proxy";
        const uint8_t *op = ios_xpc_field(event,"message"), *id = ios_xpc_field(event,"facilityID");
        if (!op || read_le32(op) != 0x3000 || read_le64(op+4) != UINT64_C(0x636f6e6e656374) ||
            !id || read_le32(id) != 0x9000 || read_le32(id+4) != sizeof proxy ||
            memcmp(id+8,proxy,sizeof proxy)) return -1;
    } else {
        const uint8_t *type = ios_xpc_field(event,class_key);
        if (!type || read_le32(type) != 0x9000 || read_le32(type+4) != sizeof connect ||
            memcmp(type+8,connect,sizeof connect)) return -1;
    }
    const uint8_t *handle = ios_xpc_field(event,"processHandle");
    if (!handle || read_le32(handle) != 0xf000) return -1;
    const uint8_t *pid = ios_xpc_field(handle,"pid");
    if (!pid || read_le32(pid) != 0x3000 || read_le64(pid+4) != (uint32_t)getpid()) return -1;
    uint32_t voucher = read_le32(msg+16);
    if (voucher && !ios_is_voucher(voucher)) return -1;

    /* FBWorkspaceServer acknowledges a connect with a new connect event
     * identifying the system shell as the peer. */
    uint32_t words[128] = {18u<<8,0,0,reply,0,0x20000000,0x58504321,5,0xf000,0,1};
    uint32_t *p;
    if (facility) {
        p = ios_xpc_put_text(words+11,"result-bool");
        *p++ = 0x2000;
        *p++ = 1;
    } else {
        uint32_t *e = ios_xpc_put_text(words+11,"event");
        e[0] = 0xf000; e[2] = 2;
        p = ios_xpc_put_string(e+3,class_key,connect);
        uint32_t *h = ios_xpc_put_text(p,"processHandle");
        h[0] = 0xf000; h[2] = 5;
        p = ios_xpc_put_string(h+3,class_key,"FBSProcessHandle");
        p = ios_xpc_put_string(p,"name","SpringBoard");
        p = ios_xpc_put_string(p,"bundleID","com.apple.springboard");
        p = ios_xpc_put_string(p,"bundlePath","/System/Library/CoreServices/SpringBoard.app");
        p = ios_xpc_put_text(p,"pid");
        *p++ = 0x3000;
        *p++ = ios_springboard_pid();
        *p++ = 0;
        h[1] = (p-h-2)*4; e[1] = (p-e-2)*4;
    }
    words[1] = (p-words)*4; words[9] = words[1]-40;
    if (ios_enqueue_message64(reply,words,words[1])) return -1;
    ios_ports[(reply>>8)-1].last->sender_pid = ios_springboard_pid();
    if (!facility && ios_frontboard_create_scene(ios_ports[(read_le32(msg+8)>>8)-1].xpc_peer, handle))
        return -1;
    ios_ports[(read_le32(msg+28)>>8)-1].send_refs--;
    if (voucher && msg[2] == 17) ios_ports[(voucher>>8)-1].send_refs--;
    return 0;
}

static long ios_archive_begin(FILE *stream, int tag)
{
    uint64_t last = 0;
    fputc(tag, stream);
    long offset = ftell(stream);
    fwrite(&last, sizeof last, 1, stream);
    return offset;
}

static int ios_archive_end(FILE *stream, long offset)
{
    long end = ftell(stream);
    if (end < 1 || offset < 0 || fseek(stream, offset, SEEK_SET)) return -1;
    uint64_t last = (uint64_t)end - 1;
    return fwrite(&last, sizeof last, 1, stream) != 1 || fseek(stream, end, SEEK_SET);
}

/* All strings supplied here are short Foundation coding keys or class names. */
static void ios_archive_cstring(FILE *stream, const char *s)
{
    size_t length = strlen(s) + 1;
    if (length < 15) fputc(0x70 + length, stream);
    else {
        unsigned bytes = length <= UINT8_MAX ? 1 : length <= UINT16_MAX ? 2 : 4;
        fputc(0x7f,stream);
        fputc(0x10+bytes,stream);
        for (unsigned i=0;i<bytes;i++) fputc(length>>(8*i),stream);
    }
    fwrite(s, 1, length, stream);
}

static int ios_invocation_reply(uint32_t port, const uint8_t *sequence, char *bytes, size_t length)
{
    uint32_t padded = ((uint32_t)length + 3) & ~3u;
    uint32_t header[] = {18u<<8, 84+padded, 0, port, 0, 0x20000000, 0x58504321, 5,
                         0xf000, 44+padded, 2};
    uint8_t *reply = calloc(1, header[1]);
    if (!reply) { free(bytes); return -1; }
    memcpy(reply, header, sizeof header);
    memcpy(reply+44, "sequence", 9);
    memcpy(reply+56, sequence, 12);
    memcpy(reply+68, "root", 5);
    uint32_t data_header[] = {0x8000, (uint32_t)length};
    /* root is a padded eight-byte key followed by the data header. */
    memcpy(reply+76, data_header, 8);
    memcpy(reply+84, bytes, length);
    free(bytes);
    int result = ios_enqueue_message64(port, reply, header[1]);
    free(reply);
    return result;
}

static int ios_archive_expect(struct ios_archive_cursor *c, const char *s)
{
    char text[64];
    return ios_archive_string(c,text,sizeof text) || strcmp(text,s);
}

static int ios_identifier_request(const uint8_t *msg, size_t size)
{
    uint32_t port = read_le32(msg+12);
    if (!ios_port_is(port,IOS_REPLY) || size < 44 || read_le32(msg+24) != 0x58504321 ||
        read_le32(msg+28) != 5 || read_le32(msg+32) != 0xf000 ||
        ios_xpc_extent(msg+32,size-32) != size-32) return -1;
    const uint8_t *root = ios_xpc_field(msg+32,"root"), *seq = ios_xpc_field(msg+32,"sequence");
    if (!seq || read_le32(seq) != 0x4000 || !root || read_le32(root) != 0x8000 ||
        read_le32(root+4) < 8 || memcmp(root+8,"bplist16",8)) return -1;
    struct ios_archive_cursor c = {root+8,root+16,root+8+read_le32(root+4)}, outer,inv;
    if (ios_archive_container(&c,&outer,0xd0) || c.p != c.end || ios_archive_expect(&outer,"inv") ||
        ios_archive_container(&outer,&inv,0xd0) || outer.p != outer.end ||
        ios_archive_expect(&inv,"$class") || ios_archive_expect(&inv,"NSInvocation") ||
        ios_archive_expect(&inv,"ty") || ios_archive_expect(&inv,"v@:q@?") ||
        ios_archive_expect(&inv,"se") || ios_archive_expect(&inv,"getIdentifierOfType:completionHandler:"))
        return -1;
    if (getenv("LUNARIA_TRACE_SVC")) {
        fprintf(stderr,"[ios] getIdentifierOfType args:");
        for (const uint8_t *q = inv.p; q < inv.end; q++) fprintf(stderr," %02x",*q);
        fputc('\n',stderr);
    }
    /* Type 0 is the vendor identifier, type 1 the advertising identifier. */
    uint8_t args[] = {0xe0,0x11,0,0xe0,0xe0};
    if ((size_t)(inv.end-inv.p) != sizeof args || inv.p[1] != 0x11 || inv.p[2] > 1) return -1;
    args[2] = inv.p[2];
    if (memcmp(inv.p,args,sizeof args)) return -1;
    uint8_t identifier[16];
    memcpy(identifier,ios_vendor_uuid,sizeof identifier);
    if (args[2]) identifier[0] ^= 0xff; /* a stable identifier distinct from the vendor's */
    char *bytes = NULL;
    size_t length = 0;
    FILE *f = open_memstream(&bytes,&length);
    if (!f) return -1;
    fwrite("bplist16",1,8,f);
    long top = ios_archive_begin(f,0xd0);
    ios_archive_cstring(f,"inv");
    long call = ios_archive_begin(f,0xd0);
    ios_archive_cstring(f,"$class"); ios_archive_cstring(f,"NSInvocation");
    ios_archive_cstring(f,"ty"); ios_archive_cstring(f,"v@?@");
    ios_archive_cstring(f,"rb"); fputc(0xb0,f);
    fputc(0xe0,f);
    long uuid = ios_archive_begin(f,0xd0);
    ios_archive_cstring(f,"$class"); ios_archive_cstring(f,"NSUUID");
    ios_archive_cstring(f,"NS.uuidbytes");
    fputc(0x4f,f); fputc(0x11,f); fputc(16,f);
    fwrite(identifier,1,16,f);
    int error = ios_archive_end(f,uuid) || ios_archive_end(f,call) || ios_archive_end(f,top) || ferror(f);
    if (fclose(f) || error) { free(bytes); return -1; }
    return ios_invocation_reply(port,seq,bytes,length);
}

/* profiled: a device without configuration profiles or MDM answers each check-in with no error. */
static int ios_profiled_request(const uint8_t *msg, size_t size)
{
    uint32_t port = read_le32(msg+12);
    if (!ios_port_is(port,IOS_REPLY) || size < 44 || read_le32(msg+24) != 0x58504321 ||
        read_le32(msg+28) != 5 || read_le32(msg+32) != 0xf000 ||
        ios_xpc_extent(msg+32,size-32) != size-32) return -1;
    const uint8_t *root = ios_xpc_field(msg+32,"root"), *seq = ios_xpc_field(msg+32,"sequence");
    if (!seq || read_le32(seq) != 0x4000 || !root || read_le32(root) != 0x8000 ||
        read_le32(root+4) < 8 || memcmp(root+8,"bplist16",8)) return -1;
    struct ios_archive_cursor c = {root+8,root+16,root+8+read_le32(root+4)}, outer,inv;
    char type[32], method[96];
    if (ios_archive_container(&c,&outer,0xd0) || c.p != c.end || ios_archive_expect(&outer,"inv") ||
        ios_archive_container(&outer,&inv,0xd0) || outer.p != outer.end ||
        ios_archive_expect(&inv,"$class") || ios_archive_expect(&inv,"NSInvocation") ||
        ios_archive_expect(&inv,"ty") || ios_archive_string(&inv,type,sizeof type) ||
        ios_archive_expect(&inv,"se") || ios_archive_string(&inv,method,sizeof method)) return -1;
    if (getenv("LUNARIA_TRACE_SVC")) fprintf(stderr,"[ios] profiled %s (%s)\n",method,type);
    if (strcmp(method,"checkInWithCompletion:")) return -1;
    char *bytes = NULL;
    size_t length = 0;
    FILE *f = open_memstream(&bytes,&length);
    if (!f) return -1;
    fwrite("bplist16",1,8,f);
    long top = ios_archive_begin(f,0xd0);
    ios_archive_cstring(f,"inv");
    long call = ios_archive_begin(f,0xd0);
    ios_archive_cstring(f,"$class"); ios_archive_cstring(f,"NSInvocation");
    ios_archive_cstring(f,"ty"); ios_archive_cstring(f,"v@?@");
    ios_archive_cstring(f,"rb"); fputc(0xb0,f);
    fputc(0xe0,f);
    fputc(0xe0,f); /* nil NSError, written like the unset block target */
    int error = ios_archive_end(f,call) || ios_archive_end(f,top) || ferror(f);
    if (fclose(f) || error) { free(bytes); return -1; }
    return ios_invocation_reply(port,seq,bytes,length);
}

static int ios_usernotify_request(const uint8_t *msg, size_t size)
{
    uint32_t port = read_le32(msg+12);
    if (!ios_main_manifest || size < 44 || read_le32(msg+24) != 0x58504321 ||
        read_le32(msg+28) != 5 || read_le32(msg+32) != 0xf000 ||
        ios_xpc_extent(msg+32,size-32) != size-32) return -1;
    const uint8_t *root = ios_xpc_field(msg+32,"root");
    if (!root || read_le32(root) != 0x8000 || read_le32(root+4) < 8 ||
        memcmp(root+8,"bplist16",8)) return -1;
    struct ios_archive_cursor c = {root+8,root+16,root+8+read_le32(root+4)}, outer,inv;
    char type[32], method[96], bundle[256];
    if (ios_archive_container(&c,&outer,0xd0) || c.p != c.end || ios_archive_expect(&outer,"inv") ||
        ios_archive_container(&outer,&inv,0xd0) || outer.p != outer.end ||
        ios_archive_expect(&inv,"$class") || ios_archive_expect(&inv,"NSInvocation") ||
        ios_archive_expect(&inv,"ty") || ios_archive_string(&inv,type,sizeof type) ||
        ios_archive_expect(&inv,"se") || ios_archive_string(&inv,method,sizeof method)) return -1;
    if (getenv("LUNARIA_TRACE_SVC")) fprintf(stderr,"[ios] UserNotifications %s (%s)\n",method,type);
    /* One-way removals have nothing to answer: no notification is ever pending or delivered here. */
    if (luna_streq(method, "removeAllPendingNotificationRequestsForBundleIdentifier:") ||
        luna_streq(method, "removeAllDeliveredNotificationsForBundleIdentifier:")) return 0;
    if (luna_streq(method, "requestAuthorizationWithOptions:forBundleIdentifier:completionHandler:")) {
        /* The device has not granted notification rights: completion(NO, nil). */
        const uint8_t *seq = ios_xpc_field(msg+32,"sequence");
        if (!seq || read_le32(seq) != 0x4000 || (!ios_port_is(port,IOS_RECEIVE) && !ios_port_is(port,IOS_REPLY))) return -1;
        char *bytes = NULL;
        size_t length = 0;
        FILE *f = open_memstream(&bytes,&length);
        if (!f) return -1;
        fwrite("bplist16",1,8,f);
        long top = ios_archive_begin(f,0xd0);
        ios_archive_cstring(f,"inv");
        long call = ios_archive_begin(f,0xd0);
        ios_archive_cstring(f,"$class"); ios_archive_cstring(f,"NSInvocation");
        ios_archive_cstring(f,"ty"); ios_archive_cstring(f,"v@?B@");
        ios_archive_cstring(f,"rb"); fputc(0xb0,f);
        fputc(0xe0,f); fputc(0xc0,f); fputc(0xe0,f);
        int bad = ios_archive_end(f,call) || ios_archive_end(f,top) || ferror(f);
        if (fclose(f) || bad) { free(bytes); return -1; }
        return ios_invocation_reply(port,seq,bytes,length);
    }
    int observe = luna_streq(method, "setObservingUserNotifications:forBundleIdentifier:");
    int collection = luna_streq(method, "getPendingNotificationRequestsForBundleIdentifier:withCompletionHandler:") ||
                     luna_streq(method, "getDeliveredNotificationsForBundleIdentifier:withCompletionHandler:");
    int enabled = 0;
    if (observe) {
        if (port || strcmp(type,"v@:B@") || inv.end-inv.p < 2 || *inv.p++ != 0xe0 ||
            (*inv.p != 0xb0 && *inv.p != 0xc0)) return -1;
        enabled = *inv.p++ == 0xb0;
    } else if ((!collection && strcmp(method,"getNotificationSettingsForBundleIdentifier:withCompletionHandler:")) ||
               strcmp(type,"v@:@@?") || (!ios_port_is(port,IOS_RECEIVE) && !ios_port_is(port,IOS_REPLY))) return -1;
    const char *identifier = plist_get_string_ptr(plist_dict_get_item(ios_main_manifest,"CFBundleIdentifier"),NULL);
    if (inv.p == inv.end || *inv.p++ != 0xe0 || ios_archive_string(&inv,bundle,sizeof bundle) ||
        !identifier || strcmp(bundle,identifier)) return -1;
    if (observe) {
        if (inv.p != inv.end) return -1;
        ios_ports[(read_le32(msg+8)>>8)-1].observes_notifications = enabled;
        return 0;
    }
    const uint8_t *seq = ios_xpc_field(msg+32,"sequence");
    if (!seq || read_le32(seq) != 0x4000 || inv.end-inv.p != 2 ||
        inv.p[0] != 0xe0 || inv.p[1] != 0xe0) return -1;
    char *bytes = NULL;
    size_t length = 0;
    FILE *f = open_memstream(&bytes,&length);
    if (!f) return -1;
    fwrite("bplist16",1,8,f);
    long top = ios_archive_begin(f,0xd0);
    ios_archive_cstring(f,"inv");
    long call = ios_archive_begin(f,0xd0);
    ios_archive_cstring(f,"$class"); ios_archive_cstring(f,"NSInvocation");
    ios_archive_cstring(f,"ty"); ios_archive_cstring(f,"v@?@");
    ios_archive_cstring(f,"rb"); fputc(0xb0,f);
    fputc(0xe0,f);
    long settings = ios_archive_begin(f,0xd0);
    ios_archive_cstring(f,"$class");
    int error = 0;
    if (collection) {
        ios_archive_cstring(f,"NSArray");
        ios_archive_cstring(f,"NS.objects");
        long objects = ios_archive_begin(f,0xa0);
        error = ios_archive_end(f,objects);
    } else {
        /* +emptySettings initializes all eight properties to zero. */
        ios_archive_cstring(f,"UNNotificationSettings");
    }
    error |= ios_archive_end(f,settings) || ios_archive_end(f,call) || ios_archive_end(f,top) || ferror(f);
    if (fclose(f) || error) { free(bytes); return -1; }
    return ios_invocation_reply(port,seq,bytes,length);
}

/* NSXPC encodes a set of LS queries and returns a dictionary keyed by the
 * queries themselves, each mapping to the array of matching proxies. */
static int ios_mapdb_request(const uint8_t *msg, size_t size)
{
    uint32_t port = read_le32(msg+12);
    if (!ios_main_manifest || (!ios_port_is(port,IOS_REPLY) && !ios_port_is(port,IOS_RECEIVE)) || size < 44 ||
        read_le32(msg+24) != 0x58504321 || read_le32(msg+28) != 5 ||
        read_le32(msg+32) != 0xf000 || ios_xpc_extent(msg+32,size-32) != size-32) return -1;
    const uint8_t *root = ios_xpc_field(msg+32,"root"), *seq = ios_xpc_field(msg+32,"sequence");
    if (!root || read_le32(root) != 0x8000 || read_le32(root+4) < 8 ||
        memcmp(root+8,"bplist16",8) || !seq || read_le32(seq) != 0x4000) return -1;
    struct ios_archive_cursor c = {root+8,root+16,root+8+read_le32(root+4)}, outer,inv,set,arr,query;
    const char *query_class = "_LSCurrentBundleProxyQuery";
    {
        /* -getServerStoreWithCompletionHandler: carries no store here: nil store, nil URL, nil error. */
        struct ios_archive_cursor p = c, po, pi;
        if (ios_ports[(ios_mapdb_service>>8)-1].host_receiver &&
            !ios_archive_container(&p,&po,0xd0) && !ios_archive_expect(&po,"inv") &&
            !ios_archive_container(&po,&pi,0xd0) && !ios_archive_expect(&pi,"$class") &&
            !ios_archive_expect(&pi,"NSInvocation") && !ios_archive_expect(&pi,"ty") &&
            !ios_archive_expect(&pi,"v@:@?") && !ios_archive_expect(&pi,"se") &&
            !ios_archive_expect(&pi,"getServerStoreWithCompletionHandler:")) {
            char *reply = NULL;
            size_t length = 0;
            FILE *f = open_memstream(&reply,&length);
            if (!f) return -1;
            fwrite("bplist16",1,8,f);
            long top = ios_archive_begin(f,0xd0);
            ios_archive_cstring(f,"inv");
            long call = ios_archive_begin(f,0xd0);
            ios_archive_cstring(f,"$class"); ios_archive_cstring(f,"NSInvocation");
            ios_archive_cstring(f,"ty"); ios_archive_cstring(f,"v@?@@@");
            ios_archive_cstring(f,"rb"); fputc(0xb0,f);
            fputc(0xe0,f); fputc(0xe0,f); fputc(0xe0,f); fputc(0xe0,f);
            int bad = ios_archive_end(f,call) || ios_archive_end(f,top) || ferror(f);
            if (fclose(f) || bad) { free(reply); return -1; }
            return ios_invocation_reply(port,seq,reply,length);
        }
    }
    if (ios_archive_container(&c,&outer,0xd0) || ios_archive_expect(&outer,"inv") ||
        ios_archive_container(&outer,&inv,0xd0) || ios_archive_expect(&inv,"$class") ||
        ios_archive_expect(&inv,"NSInvocation") || ios_archive_expect(&inv,"ty") ||
        ios_archive_expect(&inv,"v@:@@?") || ios_archive_expect(&inv,"se") ||
        ios_archive_expect(&inv,"resolveQueries:completionHandler:") ||
        inv.p == inv.end || *inv.p++ != 0xe0 || ios_archive_container(&inv,&set,0xd0) ||
        ios_archive_expect(&set,"$class")) return -1;
    char cls[32];
    if (ios_archive_string(&set,cls,sizeof cls) || (strcmp(cls,"NSSet") && strcmp(cls,"NSMutableSet")) ||
        ios_archive_expect(&set,"NS.objects") || ios_archive_container(&set,&arr,0xa0) ||
        ios_archive_container(&arr,&query,0xd0) || ios_archive_expect(&query,"$class") ||
        ios_archive_expect(&query,query_class) || query.p != query.end || arr.p != arr.end ||
        set.p != set.end || inv.end-inv.p != 2 || inv.p[0] != 0xe0 || inv.p[1] != 0xe0) return -1;

    char *bytes = NULL;
    size_t length = 0;
    FILE *f = open_memstream(&bytes,&length);
    if (!f) return -1;
    fwrite("bplist16",1,8,f);
    long top = ios_archive_begin(f,0xd0);
    ios_archive_cstring(f,"inv");
    long call = ios_archive_begin(f,0xd0);
    ios_archive_cstring(f,"$class"); ios_archive_cstring(f,"NSInvocation");
    ios_archive_cstring(f,"ty"); ios_archive_cstring(f,"v@?@@");
    ios_archive_cstring(f,"rb"); fputc(0xb0,f);
    fputc(0xe0,f);
    long results = ios_archive_begin(f,0xd0);
    ios_archive_cstring(f,"$class"); ios_archive_cstring(f,"NSDictionary");
    ios_archive_cstring(f,"NS.keys");
    long keys = ios_archive_begin(f,0xa0), key = ios_archive_begin(f,0xd0);
    ios_archive_cstring(f,"$class"); ios_archive_cstring(f,query_class);
    int error = ios_archive_end(f,key) || ios_archive_end(f,keys);
    ios_archive_cstring(f,"NS.objects");
    long values = ios_archive_begin(f,0xa0), array = ios_archive_begin(f,0xd0);
    ios_archive_cstring(f,"$class"); ios_archive_cstring(f,"NSArray");
    ios_archive_cstring(f,"NS.objects");
    long objects = ios_archive_begin(f,0xa0), proxy = ios_archive_begin(f,0xd0);
    ios_archive_cstring(f,"$class"); ios_archive_cstring(f,"LSApplicationProxy");
    const char *pairs[][2] = {{"bundleIdentifier","CFBundleIdentifier"},{"bundleVersion","CFBundleVersion"},
        {"shortVersionString","CFBundleShortVersionString"},{"bundleExecutable","CFBundleExecutable"},
        {"localizedName","CFBundleDisplayName"},{"localizedShortName","CFBundleName"},
        {"minimumSystemVersion","MinimumOSVersion"},{"sdkVersion","DTPlatformVersion"}};
    for (unsigned i=0;i<sizeof pairs/sizeof *pairs;i++) {
        const char *value = plist_get_string_ptr(plist_dict_get_item(ios_main_manifest,pairs[i][1]),NULL);
        if (value) { ios_archive_cstring(f,pairs[i][0]); ios_archive_cstring(f,value); }
    }
    const char *dirs[] = {"bundleURL","bundleContainerURL","dataContainerURL"};
    const char *app = ios_main_member+8, *slash = strchr(app,'/');
    for (unsigned i=0;i<3;i++) {
        char url[PATH_MAX];
        int n = snprintf(url,sizeof url,"file://%s/%.*s%s",i==2 ? ios_host_data_virtual() : ios_host_bundle_virtual(),
                         i==0 && slash ? (int)(slash-app) : 0,app,i==0 ? "/" : "");
        if (n < 0 || (size_t)n >= sizeof url) { error=1; break; }
        ios_archive_cstring(f,dirs[i]);
        long object = ios_archive_begin(f,0xd0);
        ios_archive_cstring(f,"$class"); ios_archive_cstring(f,"NSURL");
        ios_archive_cstring(f,"NS.relative"); ios_archive_cstring(f,url);
        error |= ios_archive_end(f,object);
    }
    ios_archive_cstring(f,"foundBundle"); fputc(0x11,f); fputc(1,f);
    ios_archive_cstring(f,"isContainerized"); fputc(0x11,f); fputc(1,f);
    error |= ios_archive_end(f,proxy) || ios_archive_end(f,objects) || ios_archive_end(f,array) ||
             ios_archive_end(f,values) || ios_archive_end(f,results);
    fputc(0xe0,f);
    error |= ios_archive_end(f,call) || ios_archive_end(f,top) || ferror(f);
    if (fclose(f) || error || length > UINT32_MAX-88) { free(bytes); return -1; }
    return ios_invocation_reply(port,seq,bytes,length);
}

static int ios_gestalt_request(const uint8_t *msg, size_t size)
{
    char question[128];
    uint32_t port = read_le32(msg+12);
    if (!ios_port_is(port, IOS_REPLY) || ios_gestalt_question(msg, size, question, sizeof question)) return -1;
    if (getenv("LUNARIA_TRACE_SVC")) fprintf(stderr, "[ios] MobileGestalt question %s\n", question);
    int rotation = luna_streq(question, "MainDisplayRotation") || luna_streq(question, "IIYjwu1lbAyGz5t0c4ECoA");
    const char *inverse_key = "frZQaeyWLUvLjeuEK43hmg";
    int inverse = luna_streq(question, "InverseDeviceID") || !strcmp(question, inverse_key);
    if (inverse && ios_entitlements) {
        plist_t entitlements = NULL;
        plist_from_memory((const char *)ios_entitlements+8, read_be32(ios_entitlements+4)-8,
                          &entitlements, NULL);
        plist_t keys = plist_dict_get_item(entitlements, "com.apple.private.MobileGestalt.AllowedProtectedKeys");
        int entitled = 0;
        for (uint32_t i=0; i<plist_array_get_size(keys); i++) {
            const char *name = plist_get_string_ptr(plist_array_get_item(keys,i),NULL);
            if (name && (!strcmp(name,inverse_key) || luna_streq(name, "InverseDeviceID"))) entitled = 1;
        }
        plist_free(entitlements);
        if (entitled) return -1;
    }
    int device_id = luna_streq(question, "UniqueDeviceID");
    if (!inverse && !rotation && !device_id && strcmp(question, "MainScreenStaticInfo") && strcmp(question, "oBbtJ8x+s1q0OkaiocPuog")) return -1;
    const uint8_t *sequence = ios_xpc_field(msg+32, "sequence");
    if (!sequence || read_le32(sequence) != 0x4000) return -1;

    int w = arm_exec_fb_width(), h = arm_exec_fb_height();
    /* N51AP Retina panel, portrait-native coordinate system. */
    struct { int32_t width, height, dpi; float scale, rotation; int32_t display_class; } screen =
        {w < h ? w : h, w < h ? h : w, 326, 2.0f, 0.0f, -1};
    if (screen.width == 640 && screen.height == 1136) screen.display_class = 5;

    char *bytes = NULL;
    size_t length = 0;
    FILE *stream = open_memstream(&bytes, &length);
    if (!stream) return -1;
    fwrite("bplist16", 8, 1, stream);
    long root = ios_archive_begin(stream, 0xd0);
    ios_archive_cstring(stream, "inv");
    long invocation = ios_archive_begin(stream, 0xd0);
    ios_archive_cstring(stream, "$class"); ios_archive_cstring(stream, "NSInvocation");
    ios_archive_cstring(stream, "ty"); ios_archive_cstring(stream, "v@?@");
    ios_archive_cstring(stream, "rb"); fputc(0xb0, stream);
    fputc(0xe0, stream); /* unkeyed reply block argument */
    long dict = ios_archive_begin(stream, 0xd0);
    ios_archive_cstring(stream, "$class"); ios_archive_cstring(stream, "NSDictionary");
    ios_archive_cstring(stream, "NS.keys");
    long keys = ios_archive_begin(stream, 0xa0);
    ios_archive_cstring(stream, "error"); ios_archive_cstring(stream, inverse ? "logString" : "answer");
    int error = ios_archive_end(stream, keys);
    ios_archive_cstring(stream, "NS.objects");
    long values = ios_archive_begin(stream, 0xa0);
    fputc(0x11, stream); fputc(inverse ? 9 : 0, stream);
    if (inverse) {
        /* MobileGestaltHelper returns an error and diagnostic for a protected key. */
        char message[256];
        snprintf(message,sizeof message,"pid %d (%s) does not have sandbox access for %s and IS NOT appropriately entitled",
                 (int)getpid(),ios_proc_comm,inverse_key);
        ios_archive_cstring(stream,message);
    } else if (rotation) {
        fputc(0x11, stream); fputc(0, stream); /* portrait-native panel, degrees */
    } else if (device_id) {
        /* The device's 40-hex-digit UDID: stable for this emulated device. */
        ios_archive_cstring(stream, "0123456789abcdef0123456789abcdef01234567");
    } else {
        fputc(0x4f, stream); fputc(0x11, stream); fputc(sizeof screen, stream);
        fwrite(&screen, sizeof screen, 1, stream);
    }
    error |= ios_archive_end(stream, values) || ios_archive_end(stream, dict) ||
             ios_archive_end(stream, invocation) || ios_archive_end(stream, root) || ferror(stream);
    if (fclose(stream) || error || length > UINT32_MAX-88) { free(bytes); return -1; }

    return ios_invocation_reply(port,sequence,bytes,length);
}

/* A search list may itself contain search lists. Replies preserve their
 * nesting and the null slots that CoreFoundation uses to index its sources. */
static int ios_pref_reply(FILE *out, const uint8_t *request, unsigned depth)
{
    if (read_le32(request) == 0x1000)
        return fwrite(request, 4, 1, out) == 1 ? 0 : -1;
    if (read_le32(request) != 0xf000 || depth >= 64) return -1;
    const uint8_t *op = ios_xpc_field(request, "CFPreferencesOperation");
    if (!op || read_le32(op) != 0x3000) return -1;
    if (read_le64(op+4) == 1) return ios_pref_read(out, request);
    if (read_le64(op+4) != 5) return -1;
    const uint8_t *array = ios_xpc_field(request, "CFPreferencesMessages");
    if (!array || read_le32(array) != 0xe000 || read_le32(array+4) < 4) return -1;

    uint32_t count = read_le32(array+8);
    long start = ftell(out);
    const uint32_t dict[] = {0xf000, 0, 1}, list[] = {0xe000, 0, count};
    const char key[24] = "CFPreferencesMessages";
    fwrite(dict, sizeof dict, 1, out);
    fwrite(key, sizeof key, 1, out);
    long list_start = ftell(out);
    fwrite(list, sizeof list, 1, out);
    const uint8_t *p = array+12, *end = array+8+read_le32(array+4);
    for (uint32_t i = 0; i < count; ++i) {
        size_t n = ios_xpc_extent(p, end-p);
        if (!n || ios_pref_reply(out, p, depth+1)) return -1;
        p += n;
    }
    long finish = ftell(out);
    if (p != end || start < 0 || list_start < start || finish < list_start+12 ||
        (unsigned long)finish > UINT32_MAX || fseek(out, start+4, SEEK_SET)) return -1;
    uint32_t size = (uint32_t)(finish-start-8);
    fwrite(&size, sizeof size, 1, out);
    if (fseek(out, list_start+4, SEEK_SET)) return -1;
    size = (uint32_t)(finish-list_start-8);
    fwrite(&size, sizeof size, 1, out);
    return ferror(out) || fseek(out, finish, SEEK_SET) ? -1 : 0;
}

static int ios_preferences_request(const uint8_t *msg, size_t size)
{
    uint32_t reply = read_le32(msg+12);
    if (size < 44 || !ios_port_is(reply, IOS_REPLY) ||
        read_le32(msg+24) != 0x58504321 || read_le32(msg+28) != 5 ||
        read_le32(msg+32) != 0xf000 || ios_xpc_extent(msg+32,size-32) != size-32) return -1;
    char *bytes = NULL;
    size_t length = 0;
    FILE *out = open_memstream(&bytes, &length);
    if (!out) return -1;
    uint32_t header[] = {18u<<8,0,0,reply,0,0x20000000,0x58504321,5};
    fwrite(header,sizeof header,1,out);
    int error = ios_pref_reply(out, msg+32, 0);
    if (fclose(out) || error || length > UINT32_MAX) { free(bytes); return -1; }
    ((uint32_t *)bytes)[1] = (uint32_t)length;
    int result = ios_enqueue_message64(reply, bytes, length);
    free(bytes);
    return result;
}

/* Receive from a guest-owned port. The queue stores the receive-side header. */
static void ios_audit_token(uint32_t out[8], uint32_t pid, uint32_t uid, uint32_t gid)
{
    const uint32_t token[] = {uid,uid,gid,uid,gid,pid,0,1};
    memcpy(out,token,sizeof token);
}

static uint64_t ios_next_ulock;

static int ios_port_receive64(uint64_t *r)
{
    uint32_t name = r[4], options = r[1];
    if (ios_port_is(name, IOS_PORT_SET)) {
        for (const struct ios_port_member *member = ios_ports[(name>>8)-1].members;
             member; member = member->next) {
            if (!ios_ports[(member->name>>8)-1].first) continue;
            name = member->name;
            break;
        }
    } else if (!ios_port_is(name, IOS_RECEIVE) && !ios_port_is(name, IOS_REPLY)) {
        r[0] = 0x10004002; /* MACH_RCV_INVALID_NAME */
        return 0;
    }
    struct ios_port *port = &ios_ports[(name >> 8)-1];
    struct ios_queued_message *m = port->first;
    uint32_t self = options & 0x100 ? ios_current_thread_port(arm_exec_a64_image_tid(),0) : 0;
    struct ios_port *waiter = self ? &ios_ports[(self>>8)-1] : NULL;
    if (!m) {
        if (!(options & 0x100) && getenv("LUNARIA_TRACE_SVC"))
            fprintf(stderr, "[ios] %.8s waits on port %#x (kind %d, %u queued)\n", ios_proc_comm, name, (int)port->kind, port->queued);
        if (!(options & 0x100)) arm_exec_a64_image_wait_port(name);
        else if (!waiter) return -1;
        else if (waiter->recv_wait == name && waiter->ulock_timed_out) { /* MACH_RCV_TIMEOUT expired */
            waiter->recv_wait = 0;
            waiter->ulock_woken = waiter->ulock_timed_out = 0;
            r[0] = 0x10004003; /* MACH_RCV_TIMED_OUT */
        } else if (!r[5]) r[0] = 0x10004003;
        else {
            if (!waiter->recv_wait) {
                waiter->recv_wait = name;
                waiter->ulock_deadline = ios_clock_ns(CLOCK_MONOTONIC) + (uint32_t)r[5]*UINT64_C(1000000);
                if (waiter->ulock_deadline < ios_next_ulock) ios_next_ulock = waiter->ulock_deadline;
            }
            arm_exec_a64_image_wait_port(name);
        }
        return 0;
    }
    if (waiter && waiter->recv_wait) {
        waiter->recv_wait = 0;
        waiter->ulock_deadline = 0;
        waiter->ulock_woken = waiter->ulock_timed_out = 0;
    }
    static const uint8_t trailer_sizes[] = {8, 12, 20, 52, 60};
    unsigned elements = (options >> 24) & 15;
    uint32_t trailer[17] = {0, elements < sizeof trailer_sizes ? trailer_sizes[elements] : 68, port->sequence, m->sender_uid, m->sender_gid};
    ios_audit_token(trailer+5,m->sender_pid,m->sender_uid,m->sender_gid);
    memcpy(trailer+13, &port->context, sizeof port->context);
    size_t aligned = ((size_t)m->size+3) & ~(size_t)3;
    size_t total = aligned + trailer[1];
    if (total > r[3] && (options & 4)) {
        uint8_t *header = arm_exec_a64_image_pointer(r[0], 24, 2);
        if (!header) r[0] = 0x10004008;
        else {
            memcpy(header+4, &m->size, 4);
            if (options & 8) memcpy(header+12, &name, 4);
            r[0] = 0x10004004;
        }
        return 0;
    }
    if (total > r[3]) r[0] = 0x10004004;
    else {
        uint8_t *out = arm_exec_a64_image_pointer(r[0], total, 2);
        if (!out) r[0] = 0x10004008;
        else {
            if (m->received_right)
                ios_ports[(m->received_right >> 8)-1].receive_transferred = 0;
            if (m->local_rights) {
                if (read_le32(m->bytes+16)) ios_ports[(read_le32(m->bytes+16)>>8)-1].send_refs++;
                unsigned count = read_le32(m->bytes)>>31 ? read_le32(m->bytes+24) : 0;
                for (unsigned i=0; i<count; i++) {
                    uint8_t *d = m->bytes+28+12*i;
                    uint32_t n = read_le32(d);
                    if (!n || n == UINT32_MAX) continue;
                    struct ios_port *right = &ios_ports[(n>>8)-1];
                    if (d[10] == 16) right->receive_transferred = 0;
                    else {
                        if (d[10] == 20) right->make_send_count++;
                        right->send_refs++;
                        d[10] = 17;
                    }
                }
            }
            memcpy(out, m->bytes, m->size);
            memset(out+m->size, 0, aligned-m->size);
            memcpy(out+aligned, trailer, trailer[1]);
            r[0] = 0;
        }
    }
    port->sequence++;
    port->first = m->next;
    if (!port->first) port->last = NULL;
    port->queued--;
    free(m);
    return ios_send_possible(name);
}

/* Start or reuse a pthread workqueue thread at the registered upcall. */
static int ios_workq_worker(uint32_t priority, int manager, struct ios_knote *mach)
{
    uint32_t port = manager ? ios_pthread.manager_port : 0;
    struct ios_knote *note = NULL;
    if (manager) {
        if ((port && !ios_ports[(port >> 8)-1].worker_idle) || !ios_pthread.kevent_delivery) return 0;
        note = ios_workq_events;
        while (note && (!note->active || note->disabled ||
                        !(read_le32(note->event+12) & 0x02000000))) note = note->next;
        if (!note) return 0;
    } else {
        for (uint32_t i = 0; i < ios_port_count; i++) {
            uint32_t name = ((i+1) << 8) | 3;
            if (ios_ports[i].worker_idle && name != ios_pthread.manager_port) {
                port = name;
                break;
            }
        }
    }
    const unsigned guard = 16384, stack = 512 * 1024, capacity = 16;
    uint64_t extent = guard + stack + ((ios_pthread.size+guard-1) & ~(guard-1));
    uint64_t base = port ? ios_ports[(port >> 8)-1].workq_base :
                          arm_exec_a64_image_allocate(0, extent, guard-1, 3, 1);
    if (!base) return -12;
    uint64_t self = base + guard + stack, list = (manager || mach) ? self - capacity*72 : self;
    uint64_t sp = list-128;
    uint8_t *event = (manager || mach) ? arm_exec_a64_image_pointer(list, capacity*72, 2) : NULL;
    int reuse = port != 0;
    unsigned count = 0;
    if (((manager || mach) && !event) || (!reuse && arm_exec_a64_image_protect(base, guard, 0))) goto fail;
    struct ios_knote *batch[16];
    for (; note && count < capacity; note = note->next) {
        if (!note->active || note->disabled || !(read_le32(note->event+12) & 0x02000000)) continue;
        memcpy(event, note->event, 72);
        memcpy(event+24, &note->fflags, 4);
        batch[count++] = note;
        event += 72;
    }
    if (mach && (mach->deferred_delete || mach->vanished)) {
        memcpy(event, mach->event, 24);
        uint32_t flags = ((mach->deferred_delete ? 0x192u : 0x390u) << 16) | (uint16_t)-8;
        memcpy(event+8,&flags,4);
        memset(event+24,0,48);
        batch[count++] = mach;
    } else if (mach && (int16_t)read_le32(mach->event+8) != -8) {
        /* A descriptor that became readable or writable: the event goes to the worker as it stands. */
        memcpy(event, mach->event, 72);
        memset(event+24, 0, 4);
        batch[count++] = mach;
    } else if (mach) {
        struct ios_port *source = &ios_ports[(mach->ident >> 8)-1];
        uint32_t options = read_le32(mach->event+24), status = 0;
        uint64_t data = mach->ident;
        if (getenv("LUNARIA_TRACE_SVC"))
            fprintf(stderr, "[ios] workq mach receive port=%#x id=%u bytes=%u\n",
                    (uint32_t)mach->ident, read_le32(source->first->bytes+20), source->first->size);
        memcpy(event, mach->event, 72);
        if (options & 2) {
            uint64_t addr = read_le64(event+40), size = read_le64(event+48);
            uint32_t message_size = source->first->size;
            uint64_t aligned = ((uint64_t)message_size+3) & ~UINT64_C(3);
            unsigned elements = (options >> 24) & 15;
            static const uint8_t sizes[] = {8,12,20,52,60};
            uint64_t needed = aligned + (elements < sizeof sizes ? sizes[elements] : 68);
            if (!size) {
                size = needed < 32768 ? needed : 32768;
                sp = (list-size) & ~UINT64_C(15);
                addr = sp;
                sp -= 128;
                options |= 12;
            }
            if (size < needed && (options & 4)) status = 0x10004004;
            else {
                uint64_t receive[] = {addr, options | 0x100, 0, size, mach->ident, 0};
                if (ios_port_receive64(receive)) goto fail;
                status = (uint32_t)receive[0];
            }
            size = status == 0x10004004 ? message_size : status ? 0 : needed;
            if (status != 0x10004004 || !(options & 8)) data = 0;
            memcpy(event+40,&addr,8);
            memcpy(event+48,&size,8);
        }
        memcpy(event+24,&status,4);
        memcpy(event+32,&data,8);
        batch[count++] = mach;
    }
    if (!port) port = ios_port_acquire(IOS_THREAD);
    if (!port) goto fail;
    uint64_t tls = ios_pthread.tsd_offset ? self + ios_pthread.tsd_offset : 0;
    unsigned qos_bits = (priority >> 8) & 63;
    unsigned qos = 0;
    /* Darwin classes are maintenance, background, utility, default, initiated, interactive. */
    static const uint8_t classes[] = {5, 9, 17, 21, 25, 33};
    if (qos_bits) qos = classes[31u - (unsigned)__builtin_clz(qos_bits)];
    uint32_t flags = 0x40000 | (manager ? 0x180000 : mach ? 0x80000 : 0) | (tls ? 0x200000 : 0) | qos;
    if (priority & 0x80000000) flags |= 0x10000;
    uint64_t args[] = {self, port, base+guard, (manager || mach) ? list : 0, flags, count};
    int tid = ios_ports[(port >> 8)-1].thread_id;
    if (tid) {
        args[4] |= 0x20000; /* WQ_FLAG_THREAD_REUSE */
        arm_exec_a64_image_restart(tid, ios_pthread.workqueue_start, sp, args, tls);
    } else tid = arm_exec_a64_image_thread(ios_pthread.workqueue_start, sp, args, tls);
    if (tid < 0) {
        ios_ports[(port >> 8)-1].send_refs = 0;
        goto fail;
    }
    for (unsigned j = 0; j < count; j++) {
        unsigned flags = read_le32(batch[j]->event+8) >> 16;
        if (((flags & 0x190) == 0x190 || batch[j]->vanished) && !batch[j]->deferred_delete) {
            batch[j]->deferred_delete = batch[j]->disabled = 1;
            continue;
        }
        if ((flags & 0x10) || batch[j]->deferred_delete) {
            struct ios_knote **slot = &ios_workq_events;
            while (*slot != batch[j]) slot = &(*slot)->next;
            *slot = batch[j]->next;
            free(batch[j]);
            continue;
        }
        if (flags & 0x20) batch[j]->active = 0;
        if (flags & 0x80) batch[j]->disabled = 1;
    }
    ios_ports[(port >> 8)-1].thread_id = tid;
    ios_ports[(port >> 8)-1].workq_base = base;
    ios_ports[(port >> 8)-1].worker_idle = 0;
    if (manager) {
        ios_pthread.manager_tid = tid;
        ios_pthread.manager_port = port;
    }
    return 0;
fail:
    if (!reuse) ios_vm_unmap64(base, extent);
    return -12;
}

struct ios_mutex_event {
    struct ios_mutex_event *next;
    uint64_t address;
    uint32_t generation, thread;
};
static struct ios_mutex_event *ios_mutex_events;

static int ios_mutex64(uint64_t *regs, uint32_t *flags)
{
    int wait = regs[16] == 301, firstfit = (regs[4] & 0x1c0) == 0x80;
    uint32_t thread = 0, gen = (uint32_t)regs[1] & ~255u;
    if (wait) {
        thread = ios_current_thread_port(arm_exec_a64_image_tid(), 0);
        if (!thread) return ios_bsd_result64(regs, flags, -12);
        struct ios_port *t = &ios_ports[(thread >> 8)-1];
        if (t->rw_grant) {
            uint32_t result = t->rw_grant;
            t->rw_grant = 0;
            return ios_bsd_result64(regs, flags, result);
        }
    } else gen = ((uint32_t)regs[2] & ~255u) + 256;
    struct ios_mutex_event **tail = &ios_mutex_events, **match = NULL;
    uint32_t highest = gen;
    while (*tail) {
        struct ios_mutex_event *e = *tail;
        if (e->address == regs[0]) {
            if (e->thread && (int32_t)(e->generation-highest) > 0) highest = e->generation;
            if (!match && (wait ? !e->thread : !!e->thread) &&
                (firstfit || e->generation == gen)) match = tail;
        }
        tail = &e->next;
    }
    if (match) {
        struct ios_mutex_event *e = *match;
        uint32_t target = e->thread;
        *match = e->next;
        free(e);
        if (wait) return ios_bsd_result64(regs, flags, highest | 3u);
        ios_ports[(target >> 8)-1].rw_grant = highest | 3u;
        arm_exec_a64_image_wake_port(target ^ 1u);
    } else {
        struct ios_mutex_event *e = malloc(sizeof *e);
        if (!e) return ios_bsd_result64(regs, flags, -12);
        *e = (struct ios_mutex_event){NULL, regs[0], gen, thread};
        *tail = e;
        if (wait) {
            arm_exec_a64_image_wait_port(thread ^ 1u);
            return 0;
        }
        if (firstfit) return ios_bsd_result64(regs, flags, (uint32_t)regs[1] | 4u);
    }
    return ios_bsd_result64(regs, flags, 0);
}

/* An unlock may reach the kernel before the waiters whose tickets it covers. */
struct ios_rw_release {
    struct ios_rw_release *next;
    uint64_t address;
    uint32_t released, requested, sequence, next_reader;
    int pending, overlap;
};
static struct ios_rw_release *ios_rw_releases;

static int ios_rwlock64(uint64_t *regs, uint32_t *flags)
{
    uint64_t address = regs[0];
    struct ios_rw_release **link = &ios_rw_releases;
    while (*link && (*link)->address != address) link = &(*link)->next;
    uint32_t self = 0;
    if (regs[16] == 308) {
        if (!*link) *link = calloc(1, sizeof **link);
        if (!*link) return ios_bsd_result64(regs, flags, -12);
        (*link)->address = address;
        (*link)->pending = 1;
        (*link)->sequence = (uint32_t)regs[3] & ~255u;
        (*link)->released = (uint32_t)regs[2] & ~255u;
        (*link)->requested = (uint32_t)regs[1] & ~255u;
    } else {
        self = ios_current_thread_port(arm_exec_a64_image_tid(), 0);
        if (!self) return ios_bsd_result64(regs, flags, -12);
        struct ios_port *thread = &ios_ports[(self >> 8)-1];
        if (!thread->rw_grant && regs[16] == 306 && *link && (*link)->overlap &&
            !((regs[1] | regs[3]) & 4) && !(regs[1] & 0x80) &&
            (int32_t)(((uint32_t)regs[3] & ~255u) - (*link)->next_reader) <= 0) {
            (*link)->next_reader += 256;
            return ios_bsd_result64(regs, flags, 0x140);
        }
        if (!thread->rw_grant) {
            thread->rw_address = address;
            thread->rw_generation = (uint32_t)regs[1] & ~255u;
            thread->rw_writer = regs[16] == 307;
        }
    }
    uint32_t grant = 0;
    if (*link && (*link)->pending) {
        uint32_t base = (*link)->released;
        uint32_t distance = (*link)->requested - base;
        uint32_t count = 0, writers = 0;
        int32_t first_writer = INT32_MAX, first_ticket = INT32_MAX;
        for (uint32_t i = 0; i < ios_port_count; i++) {
            const struct ios_port *t = &ios_ports[i];
            if (t->rw_address != address) continue;
            int32_t ticket = (int32_t)(t->rw_generation - base);
            if (ticket <= (int32_t)distance) count++;
            if (ticket < first_ticket) first_ticket = ticket;
            if (t->rw_writer) {
                writers++;
                if (ticket < first_writer) first_writer = ticket;
            }
        }
        if (count && count >= distance / 256) {
            if (first_writer == first_ticket) grant = 0x103 | (writers > 1 ? 4 : 0);
            else {
                for (uint32_t i = 0; i < ios_port_count; i++)
                    if (ios_ports[i].rw_address == address &&
                        (int32_t)(ios_ports[i].rw_generation - base) < first_writer) grant += 256;
                if (writers) grant |= 5;
            }
            for (uint32_t i = 0; i < ios_port_count; i++) {
                struct ios_port *t = &ios_ports[i];
                if (t->rw_address != address) continue;
                int32_t ticket = (int32_t)(t->rw_generation - base);
                if (first_writer == first_ticket ? ticket != first_writer : ticket >= first_writer) continue;
                t->rw_address = 0;
                t->rw_grant = grant;
                arm_exec_a64_image_wake_port(((i+1) << 8) | 2);
            }
            if (!writers) {
                (*link)->pending = 0;
                (*link)->overlap = 1;
                (*link)->next_reader = (*link)->sequence + grant;
            } else {
                struct ios_rw_release *done = *link;
                *link = done->next;
                free(done);
            }
        }
    }
    if (self) {
        struct ios_port *thread = &ios_ports[(self >> 8)-1];
        if (!thread->rw_grant) {
            arm_exec_a64_image_wait_port(self ^ 1u);
            return 0;
        }
        grant = thread->rw_grant;
        thread->rw_grant = 0;
    }
    return ios_bsd_result64(regs, flags, grant);
}

static uint64_t ios_next_ulock = UINT64_MAX;

static int ios_poll_events_inner(int wait);

/* LUNARIA_TRACE_SCHED: how often the scheduler looks for work and how long it waits. */
static int ios_poll_events(int wait)
{
    static int trace = -1;
    if (trace < 0) trace = getenv("LUNARIA_TRACE_SCHED") != NULL;
    if (!trace) return ios_poll_events_inner(wait);
    static uint64_t calls, waits, waited_ns, report;
    uint64_t start = ios_clock_ns(CLOCK_MONOTONIC);
    int result = ios_poll_events_inner(wait);
    uint64_t end = ios_clock_ns(CLOCK_MONOTONIC);
    calls++;
    if (wait) { waits++; waited_ns += end - start; }
    if (end - report > 5000000000ull) {
        fprintf(stderr, "[sched] %llu calls, %llu waiting, %llu ms spent waiting in the last 5 s\n",
                (unsigned long long)calls, (unsigned long long)waits, (unsigned long long)(waited_ns/1000000));
        calls = waits = waited_ns = 0;
        report = end;
    }
    return result;
}

static int ios_expire_timers(uint64_t now)
{
    if (now >= ios_next_ulock) {
        ios_next_ulock = UINT64_MAX;
        for (uint32_t i = 0; i < ios_port_count; i++) {
            struct ios_port *thread = &ios_ports[i];
            if (!thread->ulock_deadline) continue;
            if (thread->ulock_deadline <= now) {
                thread->ulock_deadline = 0;
                thread->ulock_woken = thread->ulock_timed_out = 1;
                arm_exec_a64_image_wake_port(((i+1) << 8) | 2);
                if (thread->recv_wait) arm_exec_a64_image_wake_port(thread->recv_wait);
            } else if (thread->ulock_deadline < ios_next_ulock)
                ios_next_ulock = thread->ulock_deadline;
        }
        if (now < ios_next_timer) return 1;
    }
    ios_next_timer = UINT64_MAX;
    for (uint32_t i = 0; i < ios_port_count; i++) {
        struct ios_port *p = &ios_ports[i];
        if (!p->timer_armed) continue;
        if (p->timer_deadline > now) {
            if (p->timer_deadline < ios_next_timer) ios_next_timer = p->timer_deadline;
            continue;
        }
        uint32_t name = ((i+1)<<8)|3;
        if (p->kind == IOS_RENDER_FENCE) {
            p->timer_armed = 0;
            p->kind = p->send_refs ? IOS_DEAD_NAME : IOS_PORT_UNUSED;
            ios_wake_receivers(name);
            continue;
        }
        uint32_t expiration[12] = {17u<<8,48,0,name};
        p->timer_armed = 0;
        if (p->queued < p->queue_limit && ios_enqueue_message64(name,expiration,sizeof expiration)) return -1;
    }
    for (struct ios_knote *n = ios_workq_events; n; n = n->next) {
        if ((int16_t)read_le32(n->event+8) != -7 || n->disabled) continue;
        if (n->deadline <= now) {
            uint64_t count = 1;
            if (n->interval) count += (now-n->deadline) / n->interval;
            n->deadline = n->interval && count <= (UINT64_MAX-n->deadline)/n->interval ?
                          n->deadline + count*n->interval : UINT64_MAX;
            if (n->active) count += read_le64(n->event+32);
            memcpy(n->event+32, &count, 8);
            n->active = 1;
        }
        if (n->deadline < ios_next_timer) ios_next_timer = n->deadline;
    }
    return ios_workq_worker(ios_pthread.manager_priority, 1, NULL) < 0 ? -1 : 1;
}

static int ios_poll_events_inner(int wait)
{
    uint64_t deadline = ios_next_timer < ios_next_ulock ? ios_next_timer : ios_next_ulock;
    uint64_t now = ios_clock_ns(CLOCK_MONOTONIC);
    if (now >= deadline) return ios_expire_timers(now);
    if (ios_mach_work_pending && ios_pthread.kevent_delivery) {
        ios_mach_work_pending = 0;
        for (struct ios_knote *n = ios_workq_events; n; n = n->next) {
            if ((int16_t)read_le32(n->event+8) != -8 || n->disabled ||
                (!n->vanished && !n->deferred_delete && !ios_ports[(n->ident >> 8)-1].first)) continue;
            ios_mach_work_pending = 1;
            return ios_workq_worker(read_le32(n->event+12), 0, n) < 0 ? -1 : 1;
        }
    }
#ifdef __linux__
    static uint64_t last_look;
    uint64_t look = now;
    if (wait || look - last_look >= 500000) {
        last_look = look;
        /* Daemon links and descriptors with a read or write knote are waited on together; the wait also ends at the
         * next timer. */
        size_t nlinks = 0, nnotes = 0;
        for (struct ios_service_link *l=ios_links; l; l=l->next) nlinks++;
        struct ios_knote *notes[64];
        for (struct ios_knote *k = ios_workq_events; k && nnotes < 64; k = k->next) {
            int16_t kind = (int16_t)read_le32(k->event+8);
            if (k->disabled || k->ident >= ios_nofile_default || !ios_fds[k->ident]) continue;
            if (kind == -2 || (kind == -1 && !ios_necp_fd[k->ident])) notes[nnotes++] = k;
        }
        if (nlinks + nnotes) {
            struct pollfd local[72];
            struct pollfd *fds = nlinks + nnotes <= 72 ? local : malloc((nlinks+nnotes)*sizeof *fds);
            if (!fds) return -1;
            size_t i = 0;
            for (struct ios_service_link *l=ios_links; l; l=l->next) fds[i++] = (struct pollfd){l->fd,POLLIN,0};
            for (size_t k = 0; k < nnotes; k++)
                fds[i++] = (struct pollfd){ios_fds[notes[k]->ident]-1, (int16_t)read_le32(notes[k]->event+8) == -1 ? POLLIN : POLLOUT, 0};
            int timeout = wait ? -1 : 0;
            if (wait && deadline != UINT64_MAX) {
                uint64_t now = ios_clock_ns(CLOCK_MONOTONIC);
                uint64_t ms = deadline > now ? (deadline-now+999999)/1000000 : 0;
                timeout = ms > INT_MAX ? INT_MAX : (int)ms;
            }
            int n;
            do n = poll(fds,nlinks+nnotes,timeout); while (n < 0 && errno == EINTR);
            i = 0;
            for (struct ios_service_link *l=ios_links, *next; n>0 && l && i < nlinks; l=next,i++) {
                next = l->next;
                if (fds[i].revents && ios_link_receive(l)) {
                    fprintf(stderr, "[ios] %s: cannot receive Mach IPC from %s (poll events %#x)\n",
                            ios_proc_comm, l->path ? l->path : "parent", (unsigned)fds[i].revents);
                    n = -1;
                    break;
                }
            }
            int ready = 0;
            if (n > 0) for (size_t k = 0; k < nnotes; k++) {
                if (!fds[nlinks+k].revents) continue;
                ios_fd_refresh(notes[k]);
                ready |= notes[k]->active;
            }
            if (fds != local) free(fds);
            for (size_t k = 0; k < nnotes && ready; k++)
                if (notes[k]->active) return ios_workq_worker(ios_pthread.manager_priority, 0, notes[k]) < 0 ? -1 : 1;
            if (n) return n < 0 ? -1 : 1;
        }
    }
#endif
    if (deadline == UINT64_MAX) return 0;
    now = ios_clock_ns(CLOCK_MONOTONIC);
    if (now < deadline) {
        if (!wait) return 0;
        struct timespec when = {deadline / 1000000000, deadline % 1000000000};
        int error;
        do error = clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &when, NULL);
        while (error == EINTR);
        if (error) return -1;
        now = ios_clock_ns(CLOCK_MONOTONIC);
    }
    return ios_expire_timers(now);
}

static uint32_t ios_semaphore_destroy(uint32_t name)
{
    if (!ios_port_is(name,IOS_SEMAPHORE)) return 4;
    struct ios_port *sem = &ios_ports[(name>>8)-1];
    sem->send_refs--; /* semaphore_consume_ref_t */
    if (sem->semaphore_destroyed) return 4;
    sem->semaphore_destroyed = 1;
    for (uint32_t i=0; i<ios_port_count; i++) {
        struct ios_port *t = &ios_ports[i];
        if (t->semaphore_wait == name && !t->semaphore_granted && !t->ulock_timed_out) {
            t->ulock_deadline = 0;
            arm_exec_a64_image_wake_port(((i+1)<<8)|2);
        }
    }
    return 0;
}

static uint32_t ios_semaphore_signal(uint32_t name, int all)
{
    if (!ios_port_is(name, IOS_SEMAPHORE)) return 4;
    struct ios_port *sem = &ios_ports[(name>>8)-1];
    if (sem->semaphore_destroyed) return 37;
    uint32_t next = 0;
    for (uint32_t i = 0; i < ios_port_count; i++) {
        struct ios_port *t = &ios_ports[i];
        if (t->semaphore_wait != name || t->semaphore_granted || t->ulock_timed_out) continue;
        if (all) {
            t->semaphore_granted = 1;
            t->ulock_deadline = 0;
            arm_exec_a64_image_wake_port(((i+1)<<8)|2);
        } else {
            const struct ios_port *first = next ? &ios_ports[next-1] : NULL;
            if (!first || (sem->semaphore_policy == 1 && t->base_priority != first->base_priority ?
                t->base_priority > first->base_priority : sem->semaphore_policy == 2 ?
                t->semaphore_ticket > first->semaphore_ticket : t->semaphore_ticket < first->semaphore_ticket))
                next = i+1;
        }
    }
    if (next) {
        ios_ports[next-1].semaphore_granted = 1;
        ios_ports[next-1].ulock_deadline = 0;
        arm_exec_a64_image_wake_port((next<<8)|2);
    } else if (!all) sem->semaphore_count++;
    return 0;
}

static int ios_semaphore_wait(uint32_t name, uint64_t *regs)
{
    static uint64_t ticket;
    uint32_t port = ios_current_thread_port(arm_exec_a64_image_tid(), 0);
    if (!port) { regs[0] = 3; return 0; }
    struct ios_port *t = &ios_ports[(port>>8)-1];
    if (!ios_port_is(name,IOS_SEMAPHORE) && (!name || t->semaphore_wait != name)) {
        regs[0] = 4;
        return 0;
    }
    struct ios_port *sem = &ios_ports[(name>>8)-1];
    if (t->semaphore_granted) {
        t->semaphore_granted = 0;
        t->semaphore_wait = 0;
    } else if (sem->semaphore_destroyed) {
        t->semaphore_wait = 0;
        regs[0] = 37; /* KERN_TERMINATED */
        return 0;
    } else if (sem->semaphore_count) sem->semaphore_count--;
    else {
        if (!t->semaphore_wait) t->semaphore_ticket = ++ticket;
        t->semaphore_wait = name;
        arm_exec_a64_image_wait_port(port ^ 1u);
        return 0;
    }
    regs[0] = 0;
    return 0;
}

static int ios_svc64(unsigned immediate, uint64_t *regs, uint32_t *flags, uint64_t *thread_pointer)
{
    static int trace = -1;
    if (trace < 0) trace = getenv("LUNARIA_TRACE_SVC") != NULL;
    if (immediate == 128 && regs[16] == IOS_STUB_SVC) {
        const char *name = ios_stub_name(regs[17] & 0xffffffffu);
        fprintf(stderr, "[ios] %s: call into %s, which the system image lacks, from %#llx\n", ios_proc_comm,
                name ? name : "?", (unsigned long long)regs[30]);
        return -1;
    }
    if (immediate == 128 && regs[16] == 0x7fe1) return ios_host_svc64(regs);
    if (immediate == 128 && regs[16] == 0x7fe2) return 2;   /* a host-created thread's start routine returned */
    if (trace) fprintf(stderr, "[ios] %.8s svc %d lr=%#llx args=%#llx,%#llx,%#llx,%#llx\n",
                       ios_proc_comm, (int32_t)regs[16], (unsigned long long)regs[30], (unsigned long long)regs[0],
                       (unsigned long long)regs[1], (unsigned long long)regs[2], (unsigned long long)regs[3]);
    if (trace) {                                  /* the path a file call names, where it names one */
        int number = (int32_t)regs[16], at = number == 463 || number == 470 || number == 466 || number == 473;
        if (number == 5 || number == 33 || number == 338 || number == 340 || number == 58 || number == 15 || at) {
            const char *path = arm_exec_a64_image_pointer(regs[at], 1, 0);
            if (path) fprintf(stderr, "[ios]   path(%d) %.200s\n", number, path);
        }
    }
    /* LUNARIA_TRACE_STACKS=<seconds>: once that long after the first call, print where every thread of every
     * process last entered a system call: for threads that are waiting, that is where they wait. */
    static int stacks = -1;
    static uint64_t stacks_start, stacks_after;
    if (stacks < 0) {
        const char *e = getenv("LUNARIA_TRACE_STACKS");
        stacks = e != NULL;
        stacks_after = e ? (uint64_t)(atof(e) * 1e9) : 0;
        stacks_start = ios_clock_ns(CLOCK_MONOTONIC);
    }
    if (stacks) {
        static struct { long tid; int number; uint64_t chain[12]; unsigned depth; char comm[16]; } last[128];
        static unsigned used;
        static pthread_mutex_t stacks_lock = PTHREAD_MUTEX_INITIALIZER;
        long tid = (long)(thread_pointer ? *thread_pointer : 0);
        uint64_t chain[12];
        unsigned depth = 0;
        chain[depth++] = regs[30];
        for (uint64_t fp = regs[29]; depth < 12; ) {
            const uint8_t *frame = arm_exec_a64_image_pointer(fp, 16, 1);
            if (!frame) break;
            chain[depth++] = read_le64(frame+8);
            if (read_le64(frame) <= fp) break;
            fp = read_le64(frame);
        }
        pthread_mutex_lock(&stacks_lock);
        unsigned k = 0;
        while (k < used && last[k].tid != tid) k++;
        if (k == used && used < 128) used++;
        if (k < 128) {
            last[k].tid = tid; last[k].number = (int32_t)regs[16]; last[k].depth = depth;
            memcpy(last[k].chain, chain, depth * sizeof chain[0]);
            snprintf(last[k].comm, sizeof last[k].comm, "%.8s", ios_proc_comm);
        }
        static int dumped;
        if (!dumped && ios_clock_ns(CLOCK_MONOTONIC) - stacks_start > stacks_after) {
            dumped = 1;
            for (unsigned t = 0; t < used; t++) {
                fprintf(stderr, "[stack] %s thread %#lx last svc %d:", last[t].comm, last[t].tid, last[t].number);
                for (unsigned f = 0; f < last[t].depth; f++) fprintf(stderr, " %#llx", (unsigned long long)last[t].chain[f]);
                fputc('\n', stderr);
            }
        }
        pthread_mutex_unlock(&stacks_lock);
    }
    if (immediate == 0x80) {
        switch ((int32_t)regs[16]) {
        case 0: { /* indirect BSD syscall, number precedes its arguments */
            if (!regs[0] || regs[0] > INT_MAX) return ios_bsd_result64(regs, flags, -78);
            uint64_t args[31];
            memcpy(args, regs, sizeof args);
            memcpy(args, regs+1, 8*sizeof *regs);
            args[16] = regs[0];
            int action = ios_svc64(immediate, args, flags, thread_pointer);
            regs[0] = args[0];
            return action;
        }
        case -21: case -22: case -23: { /* port names and dispositions are 32-bit */
            uint32_t args[16] = {regs[0], regs[1], regs[2], regs[3]};
            args[12] = regs[16];
            uint32_t unused = 0;
            int action = ios_svc(immediate, args, &unused);
            regs[0] = args[0];
            return action;
        }
        case -16: {
            if (!ios_port_is(regs[0], IOS_TASK)) { regs[0] = 4; return 0; }
            if (regs[1] != 1 && regs[1] != 3) break;
            void *out = arm_exec_a64_image_pointer(regs[2], 4, 2);
            if (!out) { regs[0] = 1; return 0; }
            uint32_t name = ios_port_acquire(regs[1] == 3 ? IOS_PORT_SET : IOS_RECEIVE);
            if (name) {
                ios_ports[(name >> 8)-1].send_refs = 0;
                memcpy(out, &name, 4);
            }
            regs[0] = name ? 0 : 3;
            return 0;
        }
        case -17: /* mach_port_destroy */
            if (!ios_port_is(regs[0], IOS_TASK)) regs[0] = 4;
            else if (ios_port_is(regs[1], IOS_PORT_SET)) regs[0] = ios_port_set_refs(regs[0], regs[1], -1);
            else regs[0] = ios_drop_receive(regs[1], 0);
            return 0;
        case -19: /* mach_port_mod_refs */
            if (regs[2] == 1) {
                if (!ios_port_is(regs[0], IOS_TASK)) regs[0] = 4;
                else if (!ios_port_is(regs[1], IOS_RECEIVE) && !ios_port_is(regs[1], IOS_REPLY)) regs[0] = 17;
                else if ((int32_t)regs[3] == -1) regs[0] = ios_drop_receive(regs[1], 0);
                else regs[0] = regs[3] ? 18 : 0;
                return 0;
            }
            if (regs[2] == 3) {
                regs[0] = ios_port_set_refs(regs[0], regs[1], (int32_t)regs[3]);
                return 0;
            }
            if (regs[2] != 0) break;
            regs[0] = ios_port_send_refs(regs[0], regs[1], (int32_t)regs[3], 0);
            return 0;
        case -18:
            regs[0] = ios_port_send_refs(regs[0], regs[1], -1, 1);
            return 0;
        case -41: case -42: { /* mach_port_guard / mach_port_unguard */
            uint32_t name = regs[1], index = name >> 8;
            if (!ios_port_is(regs[0], IOS_TASK)) { regs[0] = 46; return 0; }
            if ((name & 255) != 3 || !index || index > ios_port_count ||
                ios_ports[index-1].kind == IOS_PORT_UNUSED) { regs[0] = 15; return 0; }
            if (!ios_port_is(name, IOS_RECEIVE) && !ios_port_is(name, IOS_REPLY)) {
                regs[0] = 17;
                return 0;
            }
            struct ios_port *port = &ios_ports[index-1];
            if ((int32_t)regs[16] == -41) {
                if (port->context) { regs[0] = 4; return 0; }
                port->context = regs[2];
                port->options = (port->options & ~0x20u) | 1u | (regs[3] ? 0x20u : 0);
            } else {
                if (!(port->options & 1) || port->context != regs[2]) { regs[0] = 4; return 0; }
                port->context = 0;
                port->options &= ~0x21u;
            }
            regs[0] = 0;
            return 0;
        }
        case -44: { /* task_name_for_pid */
            uint32_t name = 0;
            if (ios_port_is(regs[0], IOS_TASK) && (uint32_t)regs[1] == (uint32_t)getpid())
                name = ios_port_acquire(IOS_TASK_NAME);
            void *out = arm_exec_a64_image_pointer(regs[2], sizeof name, 2);
            if (out) memcpy(out, &name, sizeof name);
            regs[0] = name ? 0 : 5;
            return 0;
        }
        case -11: { /* mach_vm_purgable_control */
            uint8_t *out = arm_exec_a64_image_pointer(regs[3], 4, 3);
            if (!ios_port_is(regs[0], IOS_TASK)) { regs[0] = 4; return 0; }
            if (!out) { regs[0] = 1; return 0; }
            uint32_t state = read_le32(out);
            regs[0] = ios_vm_purgable_control(regs[1], regs[2], &state);
            if (!regs[0]) memcpy(out, &state, sizeof state);
            return 0;
        }
        case -12: { /* mach_vm_deallocate */
            if (!ios_port_is(regs[0], IOS_TASK)) { regs[0] = 4; return 0; }
            uint64_t addr = regs[1], size = regs[2];
            static int traced;
            if (getenv("LUNARIA_TRACE_VM")) fprintf(stderr, "[ios] vm_deallocate %#llx %#llx lr=%#llx\n", (unsigned long long)addr, (unsigned long long)size, (unsigned long long)regs[30]);
            if (getenv("LUNARIA_TRACE_VM") && traced < 60 && size >= 65536) {
                traced++;
                fprintf(stderr, "[ios] vm_deallocate %#llx size %#llx frames:", (unsigned long long)addr, (unsigned long long)size);
                for (uint64_t fp = regs[29], n = 0; n < 10; n++) {
                    const uint8_t *frame = arm_exec_a64_image_pointer(fp, 16, 1);
                    if (!frame) break;
                    fprintf(stderr, " %#llx", (unsigned long long)read_le64(frame+8));
                    if (read_le64(frame) <= fp) break;
                    fp = read_le64(frame);
                }
                fputc('\n', stderr);
            }
            if (size) {
                if (addr > UINT64_MAX-size || addr+size > UINT64_MAX-16383) {
                    regs[0] = 1; return 0;
                }
                uint64_t first = addr & ~UINT64_C(16383);
                uint64_t end = (addr+size+16383) & ~UINT64_C(16383);
                ios_vm_unmap64(first, end-first);
            }
            regs[0] = 0;
            return 0;
        }
        case -10: case -15: {
            int map = (int32_t)regs[16] == -15;
            uint32_t options = regs[map ? 4 : 3], prot = map ? regs[5] : 3;
            if (!ios_port_is(regs[0], IOS_TASK)) { regs[0] = 4; return 0; }
            void *out = arm_exec_a64_image_pointer(regs[1], 8, 3);
            if (!out) { regs[0] = 1; return 0; }
            uint64_t addr = read_le64(out);
            regs[0] = ios_vm_allocate64(&addr, regs[2], map ? regs[3] : 0, options, prot);
            if (getenv("LUNARIA_TRACE_VM")) fprintf(stderr, "[ios] vm_allocate size %#llx options %#x -> %u addr %#llx\n", (unsigned long long)regs[2], options, (unsigned)regs[0], (unsigned long long)addr);
            if (!regs[0]) memcpy(out, &addr, 8);
            return 0;
        }
        case -31: {
            if (trace && (regs[1] & 3) == 2)
                fprintf(stderr, "[ios] mach receive tid=%u port=%#x options=%#x timeout=%u\n",
                        arm_exec_a64_image_tid(), (unsigned)regs[4], (unsigned)regs[1], (unsigned)regs[5]);
            if (trace && (regs[1] & 0x103) == 2) {
                uint64_t fp = regs[29];
                fprintf(stderr, "[ios] receive callers");
                for (unsigned j = 0; j < 16; j++) {
                    const uint8_t *frame = arm_exec_a64_image_pointer(fp, 16, 1);
                    if (!frame) break;
                    fprintf(stderr, " %#llx", (unsigned long long)read_le64(frame+8));
                    if (read_le64(frame) <= fp) break;
                    fp = read_le64(frame);
                }
                fputc('\n', stderr);
            }
            if ((regs[1] & 3) == 2 && !ios_port_receive64(regs)) return 0;
            uint8_t *msg = arm_exec_a64_image_pointer(regs[0], regs[2], 1);
            if (!msg || regs[2] < 24) break;
            unsigned id = read_le32(msg+20), port = read_le32(msg+12);
            if (trace) fprintf(stderr, "[ios] %.8s mach_msg id=%u dest=%#x reply=%#x bits=%#x voucher=%#x\n", ios_proc_comm,
                               id, read_le32(msg+8), port, read_le32(msg), read_le32(msg+16));
            uint32_t dest = read_le32(msg+8), bits = read_le32(msg);
            if ((regs[1] & 1) && (!dest || dest == UINT32_MAX ||
                ((dest & 255) == 3 && (dest >> 8) && (dest >> 8) <= ios_port_count &&
                 ios_ports[(dest >> 8)-1].kind == IOS_DEAD_NAME))) {
                regs[0] = 0x10000003; /* MACH_SEND_INVALID_DEST */
                return 0;
            }
            if ((regs[1] & 3) == 1 && regs[2] >= 24 && ((bits & 0xffff) == 0x14 || (bits & 0xffff) == 0x15) &&
                !(bits >> 31) && !port && !read_le32(msg+16) && ios_port_is(dest, IOS_RECEIVE)) {
                /* A process sending to a port it receives on, through a send(-once) right made on the spot:
                 * the message waits in that port's queue. */
                uint32_t size = (uint32_t)regs[2];
                uint8_t *copy = malloc(size);
                if (copy) {
                    memcpy(copy, msg, size);
                    uint32_t head[] = {18u << 8, size, 0, dest};
                    memcpy(copy, head, sizeof head);
                    int failed = ios_enqueue_message64(dest, copy, size);
                    free(copy);
                    if (!failed) { regs[0] = 0; return 0; }
                }
            }
#ifdef __linux__
            if ((regs[1]&3) == 1 && (dest&255) == 3 && (dest>>8) && (dest>>8) <= ios_port_count &&
                (ios_ports[(dest>>8)-1].remote_receiver || ios_ports[(dest>>8)-1].service_executable)) {
                if (regs[2] != read_le32(msg+4) || ios_link_send(msg,regs[2],dest)) break;
                regs[0] = 0;
                return 0;
            }
#endif
            if (bits == 18 && !port && !read_le32(msg+16) && id == 0x20000000 &&
                ios_port_is(dest, IOS_REPLY) && ios_workspace_service &&
                ios_ports[(dest>>8)-1].xpc_service == ios_workspace_service &&
                regs[2] >= 44 && read_le32(msg+24) == 0x58504321 && read_le32(msg+28) == 5 &&
                read_le32(msg+32) == 0xf000 && ios_xpc_extent(msg+32,regs[2]-32) == regs[2]-32) {
                const uint8_t *event = ios_xpc_field(msg+32,"event");
                const uint8_t *type = event && read_le32(event) == 0xf000 ?
                                      ios_xpc_field(event,"bs_encodedObjectClassName") : NULL;
                if (trace && type && read_le32(type) == 0x9000) {
                    fprintf(stderr,"[ios] workspace reply %.*s\n",(int)read_le32(type+4),type+8);
                }
                regs[0] = ios_drop_receive(dest,0);
                return 0;
            }
            if (trace && id == 3213 && regs[2] == 60)
                fprintf(stderr,"[ios] port notification name=%#x id=%u sync=%u notify=%#x disposition=%u\n",
                        read_le32(msg+48),read_le32(msg+52),read_le32(msg+56),read_le32(msg+28),msg[38]);
            if (trace && id == 200 && regs[2] == 40) fprintf(stderr, "[ios] host_info flavor=%u count=%u\n", read_le32(msg+32), read_le32(msg+36));
    if (trace && id == 3405 && regs[2] == 40)
                fprintf(stderr,"[ios] task_info flavor=%u count=%u\n",read_le32(msg+32),read_le32(msg+36));
            if (trace && id == 3603 && regs[2] == 40)
                fprintf(stderr, "[ios] thread_get_state flavor=%u count=%u\n",
                        read_le32(msg+32), read_le32(msg+36));
            if ((regs[1] & 3) == 1 && !port && (bits >> 31) &&
                ios_port_is(dest,IOS_RECEIVE) && ios_ports[(dest>>8)-1].send_refs) {
                uint32_t args[] = {0, regs[1], regs[2], 0, 0, regs[5]};
                if (!ios_service_send(args,msg)) { regs[0] = args[0]; return 0; }
            }
            if ((regs[1] & 3) == 1 && !port &&
                (bits == 17 || bits == 19 || bits == 20) &&
                (ios_port_is(dest, IOS_REPLY) || ios_port_is(dest, IOS_RECEIVE))) {
                struct ios_port *target = &ios_ports[(dest >> 8)-1];
                if (bits != 20 && !target->send_refs) { regs[0] = 0x10000003; return 0; }
                if (target->queued >= target->queue_limit) {
                    if ((regs[1] & 0x80) && target->send_possible_notify) target->send_possible_armed = 1;
                    if (!(regs[1] & 0x10) || regs[5]) break;
                    regs[0] = 0x10000004;
                    return 0;
                }
                size_t size = (uint32_t)regs[2];
                struct ios_queued_message *m = malloc(sizeof *m + size);
                if (!m) { regs[0] = 0x1000000d; return 0; }
                m->sender_pid = (uint32_t)getpid();
                m->sender_uid = ios_uid;
                m->sender_gid = ios_gid;
                m->local_rights = 0;
                m->received_right = 0;
                m->size = size;
                m->next = NULL;
                uint32_t header[] = {17u << 8, m->size, 0, dest, 0, id};
                memcpy(m->bytes, header, sizeof header);
                memcpy(m->bytes+24, msg+24, size-24);
                if (bits == 17) target->send_refs--;
                if (target->last) target->last->next = m;
                else target->first = m;
                target->last = m;
                target->queued++;
                ios_wake_receivers(dest);
                regs[0] = 0;
                return 0;
            }
            if (ios_power_service && dest == ios_power_service && (regs[1] & 3) == 3 &&
                ((id == 73007 && regs[2] == 56 && (bits & ~0xff0000u) == 0x80001513 &&
                  read_le32(msg+24) == 1 && read_le32(msg+36) == 0x01000100 &&
                  read_le32(msg+40) == read_le32(msg+52)) ||
                 (id == 73009 && regs[2] == 40 && (bits & ~0xff0000u) == 0x1513))) {
                uint32_t reply[] = {18u<<8,52,0,port,0,id+100,0,1,0,0,0,0,0,0,8};
                if (regs[3] < sizeof reply) { regs[0] = 0x10004004; return 0; }
                void *out = arm_exec_a64_image_pointer(regs[0],sizeof reply,2);
                if (!out) { regs[0] = 0x10004008; return 0; }
                uint64_t now = ios_clock_ns(CLOCK_MONOTONIC);
                struct ios_idle_assertion *slot = NULL;
                for (unsigned i = 0; i < sizeof ios_idle_assertions/sizeof *ios_idle_assertions; i++) {
                    struct ios_idle_assertion *a = &ios_idle_assertions[i];
                    if (a->release_at && now >= a->release_at) a->refs = 0;
                    if (id == 73007 ? !a->refs : a->refs && a->id == read_le32(msg+32)) {
                        slot = a;
                        break;
                    }
                }
                if (id == 73007) {
                    uint32_t n = read_le32(msg+40);
                    const char *bytes = arm_exec_a64_image_pointer(read_le64(msg+28),n,1);
                    plist_t properties = NULL;
                    if (bytes && n) plist_from_memory(bytes,n,&properties,NULL);
                    const char *type = plist_get_string_ptr(plist_dict_get_item(properties,"AssertType"),NULL);
                    const char *name = plist_get_string_ptr(plist_dict_get_item(properties,"AssertName"),NULL);
                    if (!type || !name) reply[12] = 0xe00002c2; /* kIOReturnBadArgument */
                    else if (strcmp(type,"PreventUserIdleSystemSleep") && strcmp(type,"PreventUserIdleDisplaySleep"))
                        reply[12] = 0xe00002c7; /* kIOReturnUnsupported */
                    else if (!slot) reply[12] = 0xe00002be; /* kIOReturnNoResources */
                    else {
                        const char *action = plist_get_string_ptr(plist_dict_get_item(properties,"TimeoutAction"),NULL);
                        plist_t timeout = plist_dict_get_item(properties,"TimeoutSeconds");
                        double seconds = 0;
                        if (plist_get_node_type(timeout) == PLIST_REAL) plist_get_real_val(timeout,&seconds);
                        else if (plist_get_node_type(timeout) == PLIST_UINT) {
                            uint64_t value = 0;
                            plist_get_uint_val(timeout,&value);
                            seconds = value;
                        }
                        uint64_t deadline = 0;
                        if (action && luna_streq(action, "TimeoutActionRelease") && seconds > 0 &&
                            seconds < (UINT64_MAX-now)/1e9) deadline = now+(uint64_t)(seconds*1e9);
                        if (++ios_next_assertion == 0) ++ios_next_assertion;
                        *slot = (struct ios_idle_assertion){ios_next_assertion,1,deadline};
                        reply[9] = slot->id;
                    }
                    plist_free(properties);
                } else if (!slot) reply[12] = 0xe00002f0; /* kIOReturnNotFound */
                else {
                    int32_t action = (int32_t)read_le32(msg+36);
                    if (action == -1) slot->refs--;
                    else if (action == 1 && slot->refs < UINT32_MAX) slot->refs++;
                    else reply[12] = 0xe00002c2;
                    reply[9] = slot->refs;
                }
                memcpy(out,reply,sizeof reply);
                regs[0] = 0;
                return 0;
            }
            if (ios_notify_service && dest == ios_notify_service && id == 78945693 && regs[1] == 1 &&
                regs[2] == 56 && bits == 0x80130013 && read_le32(msg+24) == 1 && read_le32(msg+36) == 0x01000100) {
                /* One-way post of a notification name (out-of-line string and its length). No
                 * client of this machine listens for the names posted so far. */
                regs[0] = 0;
                return 0;
            }
            if (ios_notify_service && read_le32(msg+8) == ios_notify_service) {
                uint8_t local[72];
                if (regs[2] > sizeof local) break;
                memcpy(local, msg, regs[2]);
                uint32_t result = 0;
                if (ios_notify_message(local, regs[1], regs[2], regs[3], regs[4], 1, &result)) break;
                if (!result && (regs[1] & 2)) {
                    unsigned bytes = read_le32(local+4)+8;
                    void *out = arm_exec_a64_image_pointer(regs[0], bytes, 2);
                    if (!out) { regs[0] = 0x10004008; return 0; }
                    memcpy(out, local, bytes);
                }
                regs[0] = result;
                return 0;
            }
            if (regs[1] == 1 && id == 0x10000000 && !port &&
                ios_port_is(read_le32(msg+8), IOS_BOOTSTRAP) &&
                read_le32(msg+4) == regs[2] && read_le32(msg) == 0x130013 &&
                ios_is_voucher(read_le32(msg+16))) {
                size_t n = regs[2]-24;
                struct ios_bootstrap_message *m = malloc(sizeof *m + n);
                if (!m) { regs[0] = 0x1000000d; return 0; }
                m->next = NULL;
                m->id = id;
                m->voucher = read_le32(msg+16);
                m->size = n;
                memcpy(m->data, msg+24, n);
                *ios_bootstrap_tail = m;
                ios_bootstrap_tail = &m->next;
                ios_bootstrap_count++;
                regs[0] = 0;
                return 0;
            }
            /* The same one-way message with its XPC payload out of line (a large one: every loaded image path). */
            if (regs[1] == 1 && id == 0x10000000 && !port && regs[2] == 44 &&
                ios_port_is(read_le32(msg+8), IOS_BOOTSTRAP) &&
                read_le32(msg+4) == regs[2] && read_le32(msg) == 0x80130013 &&
                ios_is_voucher(read_le32(msg+16)) &&
                read_le32(msg+24) == 1 && msg[39] == 1 /* MACH_MSG_OOL_DESCRIPTOR */) {
                uint64_t at = read_le64(msg+28);
                uint32_t n = read_le32(msg+40);
                const uint8_t *ool = n ? arm_exec_a64_image_pointer(at, n, 1) : NULL;
                if (!ool) { regs[0] = 0x10004008; return 0; }
                struct ios_bootstrap_message *m = malloc(sizeof *m + n);
                if (!m) { regs[0] = 0x1000000d; return 0; }
                m->next = NULL;
                m->id = id;
                m->voucher = read_le32(msg+16);
                m->size = n;
                memcpy(m->data, ool, n);
                *ios_bootstrap_tail = m;
                ios_bootstrap_tail = &m->next;
                ios_bootstrap_count++;
                regs[0] = 0;
                return 0;
            }
            if ((regs[1] & 3) == 3 && id == 0x10000000 && regs[2] >= 44 &&
                read_le32(msg+4) == regs[2] && read_le32(msg) == 0x131513 &&
                ios_port_is(read_le32(msg+8), IOS_BOOTSTRAP) &&
                port == regs[4] && ios_port_is(port, IOS_REPLY)) {
                unsigned routine = ios_xpc_domain_routine(msg+24,regs[2]-24,NULL,NULL);
                if (routine == 712) { /* libxpc connection attributes by peer pid */
                    const uint8_t *pid = ios_xpc_field(msg+32,"pid");
                    const char *app_pid = getenv("LUNARIA_IOS_APP_PID");
                    const char *bundle = getenv("LUNARIA_IOS_APP_BUNDLE_ID");
                    if (!pid || read_le32(pid) != 0x3000 || !app_pid || !bundle ||
                        read_le64(pid+4) != strtoull(app_pid,NULL,10)) break;
                    size_t words = 21 + (strlen(bundle)+4)/4;
                    uint32_t *m = calloc(words,sizeof *m);
                    if (!m) break;
                    uint32_t header[] = {18u<<8,0,0,port,0,0x20000000,0x58504321,5,0xf000,0,1};
                    memcpy(m,header,sizeof header);
                    uint32_t *attrs = ios_xpc_put_text(m+11,"attrs");
                    attrs[0] = 0xf000;
                    attrs[2] = 1;
                    uint32_t *end = ios_xpc_put_string(attrs+3,"bundle-id",bundle);
                    attrs[1] = (end-attrs-2)*4;
                    m[9] = (end-m-10)*4;
                    m[1] = (end-m)*4;
                    int error = ios_enqueue_message64(port,m,m[1]);
                    free(m);
                    if (error) break;
                    struct ios_queued_message *reply = ios_ports[(port>>8)-1].last;
                    reply->sender_pid = 1;
                    reply->sender_uid = reply->sender_gid = 0;
                    return ios_port_receive64(regs);
                }
                if (routine == 100) {
                    const uint8_t *request = ios_xpc_field(msg+32,"request");
                    if (!request || read_le32(request) != 0x9000 || strcmp((const char *)request+8,"GetJobs")) break;
                    if (ios_get_jobs(port)) break;
                    return ios_port_receive64(regs);
                }
                uint32_t reply[32];
                int bytes = ios_bootstrap_reply(msg+24, regs[2]-24, port, regs[1], reply);
                if (bytes < 0) {
                    if (trace) {
                        fprintf(stderr, "[ios] unsupported bootstrap payload:");
                        for (size_t i = 24; i < regs[2] && i < 536; i++)
                            fprintf(stderr, "%02x", msg[i]);
                        fputc('\n', stderr);
                    }
                    break;
                }
                if (regs[3] < (unsigned)bytes) { regs[0] = 0x10004004; return 0; }
                msg = arm_exec_a64_image_pointer(regs[0], bytes, 2);
                if (!msg) { regs[0] = 0x10004008; return 0; }
                memcpy(msg, reply, bytes);
                regs[0] = 0;
                return 0;
            }
            if (trace && id == 0x10000000 && bits == 0x111513 && regs[2] >= 44 &&
                read_le32(msg+32) == 0xf000 && ios_xpc_extent(msg+32,regs[2]-32) == regs[2]-32) {
                const uint8_t *plugin = ios_xpc_field(msg+32,"pluginPath");
                const uint8_t *request = ios_xpc_field(msg+32,"requestType");
                if (plugin && read_le32(plugin) == 0x9000)
                    fprintf(stderr,"[ios] Metal compiler plugin %.*s request type %llu\n",
                            (int)read_le32(plugin+4),plugin+8,
                            (unsigned long long)(request ? read_le64(request+4) : 0));
            }
            if (id == 6000044 && ios_backboard_hid_service && dest == ios_backboard_hid_service &&
                (regs[1] & 3) == 3 && regs[2] == 24 && bits == 0x131513) {
                /* BKSHIDServicesCancelTouchesOnMainDisplay: no touch is held by the host window
                 * outside the events delivered one per tick, so there is nothing to cancel. */
                uint32_t reply[] = {18u << 8, 36, 0, port, 0, id+100, 0, 1, 0};
                if (regs[3] < sizeof reply) { regs[0] = 0x10004004; return 0; }
                uint8_t *out = arm_exec_a64_image_pointer(regs[0], sizeof reply, 2);
                if (!out) { regs[0] = 0x10004008; return 0; }
                memcpy(out, reply, sizeof reply);
                regs[0] = 0;
                return 0;
            }
            if (id == 6000059 && ios_backboard_hid_service && dest == ios_backboard_hid_service &&
                (regs[1]&3) == 1 && !port && regs[2] >= 76 && (bits & ~0xff0000u) == 0x80000013 &&
                read_le32(msg+24) == 1 && read_le32(msg+36) == 0x01000100 &&
                read_le32(msg+40) == read_le32(msg+52)) {
                /* BKSHIDSetKeyCommands replaces the archived commands for this client. */
                const char *keys[2];
                size_t offset = 56;
                unsigned i;
                for (i=0; i<2; i++) {
                    if (offset+8 > regs[2]) break;
                    unsigned length = read_le32(msg+offset+4);
                    offset += 8;
                    if (!length || length > 1024 || length > regs[2]-offset ||
                        memchr(msg+offset,0,length) != msg+offset+length-1) break;
                    keys[i] = (const char *)msg+offset;
                    offset += (length+3u)&~3u;
                }
                if (i != 2 || offset+4 != regs[2]) break;
                uint32_t length = read_le32(msg+40);
                const void *bytes = arm_exec_a64_image_pointer(read_le64(msg+28),length,1);
                if (!bytes && length) { regs[0] = 0x1000000c; return 0; }
                if (!ios_key_commands) ios_key_commands = plist_new_dict();
                plist_t contexts = plist_dict_get_item(ios_key_commands,keys[0]);
                if (!contexts) {
                    contexts = plist_new_dict();
                    plist_dict_set_item(ios_key_commands,keys[0],contexts);
                }
                plist_t entry = plist_new_dict();
                plist_dict_set_item(entry,"commands",plist_new_data(length ? bytes : "",length));
                plist_dict_set_item(entry,"flags",plist_new_uint(read_le32(msg+offset)));
                plist_dict_set_item(contexts,keys[1],entry);
                regs[0] = 0;
                return 0;
            }
            if (ios_port_is(dest, IOS_RENDER_CLIENT) && id == 40208 && bits == 0x80130013 &&
                (regs[1] & 3) == 1 && read_le32(msg+24) && read_le32(msg+24) <= 2 &&
                regs[2] == 40+12*read_le32(msg+24)) {
                /* CASSetFenceWithPort is a one-way routine carrying the transaction's fence
                 * ports. The transaction is applied as soon as it commits, so a live fence is
                 * released at once and the client's right goes dead; an expired one is ignored. */
                for (uint32_t i = 0; i < read_le32(msg+24); i++) {
                    uint32_t name = read_le32(msg+28+12*i);
                    if (msg[38+12*i] != 19 || !ios_port_is(name, IOS_RENDER_FENCE)) continue;
                    struct ios_port *fence = &ios_ports[(name>>8)-1];
                    fence->timer_armed = 0;
                    fence->kind = fence->send_refs ? IOS_DEAD_NAME : IOS_PORT_UNUSED;
                    ios_wake_receivers(name);
                }
                regs[0] = 0;
                return 0;
            }
            if (ios_port_is(dest, IOS_RENDER_CLIENT) && id == 40002 && (regs[1] & 3) == 1 && (bits >> 31) &&
                ((bits & 0xffffff) == 0x13 || (bits & 0xffffff) == 0x1513) && read_le32(msg+4) == regs[2]) {
                /* CASCommit: a layer-tree transaction. The compositor draws no tree yet, so the
                 * transaction is accepted and its out-of-line data is dropped. A transaction that
                 * names a reply port is waited on by the client: it is acknowledged. */
                if (port) {
                    uint32_t ack[] = {18u<<8,36,0,port,0,40102,0,1,0};
                    if (ios_enqueue_message64(port, ack, sizeof ack)) break;
                }
                regs[0] = 0;
                return 0;
            }
            if (ios_containermanager_service && ios_service_destination(dest) &&
                ios_ports[(dest>>8)-1].xpc_service == ios_containermanager_service &&
                id == 0x10000000 && (regs[1] & 1) && ios_port_is(port, IOS_REPLY) && regs[2] >= 44 &&
                read_le32(msg+24) == 0x58504321 && read_le32(msg+32) == 0xf000) {
                /* A system group container lookup: the group exists, empty, under SystemGroup. */
                const uint8_t *group = ios_xpc_field(msg+32, "GroupIdentifier");
                const uint8_t *ident = ios_xpc_field(msg+32, "Identifier");
                const uint8_t *command = ios_xpc_field(msg+32, "Command");
                if (trace && command && read_le32(command) == 0x4000)
                    fprintf(stderr, "[ios] containermanagerd Command=%llu%s%s\n",
                            (unsigned long long)read_le64(command+4), group ? " group" : "", ident ? " identifier" : "");
                if (trace) {
                    fprintf(stderr, "[ios] containermanagerd request:");
                    for (uint32_t i = 32; i < regs[2]; i++) fputc(msg[i] >= 32 && msg[i] < 127 ? msg[i] : '.', stderr);
                    fputc('\n', stderr);
                }
                /* ios_host_unpack installs one bundle under <cache>/lunaria/ios/<identifier>.
                 * The service processes inherit the same installation directory. */
                const char *base = getenv("LUNARIA_IOS_BUNDLE_BASE");
                const char *app_id = base ? strrchr(base,'/') : NULL;
                if (app_id) ++app_id;
                if (!group && !ident && command && read_le32(command) == 0x4000) {
                    /* A query over all containers (e.g. command 20): this device has none yet, so the
                     * reply carries no error and empty identifier and UUID arrays. */
                    uint32_t w[128] = {18u<<8, 0, 0, port, 0, 0x20000000, 0x58504321, 5, 0xf000};
                    uint32_t n = 9, length_at = n++, count_at = n++;
                    memcpy(w+n, "ReplyError", sizeof "ReplyError"); n += 3;
                    w[n++] = 0x4000; w[n++] = 1; w[n++] = 0; /* ReplyError is the status: 1 means success */
                    /* The only bundle container of this device is the installed app. */
                    const uint8_t *klass = ios_xpc_field(msg+32, "ContainerClass");
                    int apps = app_id && *app_id && klass && read_le32(klass) == 0x4000 && read_le64(klass+4) == 1;
                    static const uint8_t app_uuid[16] = {0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,1};
                    memcpy(w+n, "ReplyIdsArray", sizeof "ReplyIdsArray"); n += 4;
                    w[n++] = 0xe000;
                    if (apps) {
                        size_t plen = strlen(app_id)+1;
                        if ((plen+3)/4 > sizeof w/sizeof *w - n - 32) break;
                        w[n++] = 4 + 8 + ((plen+3)&~3u); w[n++] = 1;
                        w[n++] = 0x9000; w[n++] = plen;
                        memcpy(w+n, app_id, plen); n += (plen+3)/4;
                    } else { w[n++] = 4; w[n++] = 0; }
                    memcpy(w+n, "ReplyUUIDsArray", sizeof "ReplyUUIDsArray"); n += 4;
                    w[n++] = 0xe000;
                    if (apps) {
                        w[n++] = 4 + 20; w[n++] = 1;
                        w[n++] = 0xa000;
                        memcpy(w+n, app_uuid, 16); n += 4;
                    } else { w[n++] = 4; w[n++] = 0; }
                    memcpy(w+n, "ReplyGroupIdentifiersArray", sizeof "ReplyGroupIdentifiersArray"); n += 7;
                    w[n++] = 0xe000; w[n++] = 4; w[n++] = 0;
                    w[count_at] = 4;
                    w[length_at] = (n - count_at) * 4;
                    w[1] = n * 4;
                    if (trace) { fprintf(stderr, "[ios] containermanagerd reply (%u bytes):", n*4); for (uint32_t q = 0; q < n*4; q++) { uint8_t c = ((uint8_t *)w)[q]; fputc(c >= 32 && c < 127 ? c : '.', stderr); } fputc('\n', stderr); }
                    if (ios_enqueue_message64(port, w, n * 4)) break;
                    regs[0] = 0;
                    return 0;
                }
                const uint8_t *named = group ? group : ident;
                if (!named || read_le32(named) != 0x9000 || memchr(named+8, 0, read_le32(named+4)) !=
                    named+8+read_le32(named+4)-1) break;
                char path[256];
                static const char *const system_group[] = {"private","var","containers","Shared","SystemGroup"};
                static const char *const daemon_data[] = {"private","var","mobile","Containers","Data","InternalDaemon"};
                /* A container of an installed app: class 1 is its bundle, class 2 its data. */
                const uint8_t *klass = ios_xpc_field(msg+32, "ContainerClass");
                unsigned container_class = klass && read_le32(klass) == 0x4000 ? (unsigned)read_le64(klass+4) : 0;
                int app_container = !group && (container_class == 1 || container_class == 2) &&
                                    app_id && !strcmp((const char *)named+8, app_id);
                if (app_container)
                    snprintf(path, sizeof path, container_class == 1 ?
                             "/private/var/containers/Bundle/Application/00000000-0000-0000-0000-000000000001" :
                             "/private/var/mobile/Containers/Data/Application/00000000-0000-0000-0000-000000000002");
                else if (group ? ios_make_container(system_group, 5, (const char *)named+8, path, sizeof path)
                               : ios_make_container(daemon_data, 6, (const char *)named+8, path, sizeof path)) break;
                uint32_t w[96] = {0};
                uint32_t n = 0;
                w[n++] = 18u<<8; w[n++] = 0; w[n++] = 0; w[n++] = port; w[n++] = 0; w[n++] = 0x20000000;
                w[n++] = 0x58504321; w[n++] = 5; w[n++] = 0xf000;
                uint32_t length_at = n++, count_at = n++;
                memcpy(w+n, "ReplyPath", sizeof "ReplyPath"); n += 3;          /* key + NUL, padded to 12 */
                uint32_t plen = (uint32_t)strlen(path)+1;
                if (n + 40 + (plen+3)/4 > 96) break;
                w[n++] = 0x9000; w[n++] = plen;
                memcpy(w+n, path, plen); n += (plen + 3) / 4;
                memcpy(w+n, "ReplyError", sizeof "ReplyError"); n += 3;
                w[n++] = 0x4000; w[n++] = 1; w[n++] = 0; /* ReplyError is the status: 1 means success */
                w[count_at] = 2;
                if (app_container) {
                    /* The container's identity: its identifier and UUID. */
                    uint32_t ilen = (uint32_t)strlen((const char *)named+8)+1;
                    if (n + 14 + (ilen+3u)/4 > sizeof w/sizeof *w) break;
                    memcpy(w+n, "ReplyIdentifier", sizeof "ReplyIdentifier"); n += 4;
                    w[n++] = 0x9000; w[n++] = ilen;
                    memcpy(w+n, (const char *)named+8, ilen); n += (ilen+3)/4;
                    memcpy(w+n, "ReplyUUID", sizeof "ReplyUUID"); n += 3;
                    w[n++] = 0xa000;
                    uint8_t uuid[16] = {0}; uuid[15] = container_class == 1 ? 1 : 2;
                    memcpy(w+n, uuid, 16); n += 4;
                    w[count_at] = 4;
                }
                w[length_at] = (n - count_at) * 4;
                w[1] = n * 4;
                if (ios_enqueue_message64(port, w, n * 4)) break;
                regs[0] = 0;
                return 0;
            }
            if (ios_profiled_service && ios_service_destination(dest) &&
                ios_ports[(dest>>8)-1].xpc_service == ios_profiled_service &&
                id == 0x10000000 && (regs[1] & 1) && !(bits >> 31)) {
                if (ios_profiled_request(msg, regs[2])) break;
                regs[0] = 0;
                return 0;
            }
            if (ios_commcenter_service && ios_service_destination(dest) && ios_ports[(dest>>8)-1].xpc_service == ios_commcenter_service &&
                id == 0x10000000 && (regs[1] & 1) &&
                ios_port_is(port, IOS_REPLY) && regs[2] >= 44) {
                /* CommCenter reports no baseband and no carrier: every request is answered with an
                 * empty dictionary, which CoreTelephony reads as "no value". */
                uint32_t words[] = {18u<<8,44,0,port,0,0x20000000,0x58504321,5,0xf000,4,0};
                if (ios_enqueue_message64(port, words, sizeof words)) break;
                regs[0] = 0;
                return 0;
            }
            if ((regs[1] & ~0x400b0u) == 1 && ios_service_destination(dest)) {
                uint32_t service = ios_ports[(dest>>8)-1].xpc_service;
                if (service && (service == ios_identifier_service || service == ios_mapdb_service || service == ios_usernotify_service) && id == 0x10000000) {
                    int error = service == ios_identifier_service ? ios_identifier_request(msg,regs[2]) :
                                service == ios_mapdb_service ? ios_mapdb_request(msg,regs[2]) :
                                                              ios_usernotify_request(msg,regs[2]);
                    if (error) break;
                    if (msg[2] == 17 && ios_is_voucher(read_le32(msg+16)))
                        ios_ports[(read_le32(msg+16)>>8)-1].send_refs--;
                    regs[0] = 0;
                    return 0;
                }
                if (service && (service == ios_workspace_service || service == ios_systemapp_service) &&
                    id == 0x10000000) {
                    if (service == ios_workspace_service && !(bits >> 31)) {
                        if (ios_frontboard_scene_event(msg,regs[2])) break;
                    } else if (service == ios_systemapp_service && !(bits >> 31)) {
                        if (regs[2] < 44 || !ios_port_is(port,IOS_RECEIVE) ||
                            read_le32(msg+24) != 0x58504321 || read_le32(msg+28) != 5 ||
                            read_le32(msg+32) != 0xf000 ||
                            ios_xpc_extent(msg+32,regs[2]-32) != regs[2]-32) break;
                        const uint8_t *op = ios_xpc_field(msg+32,"message");
                        const uint8_t *path = ios_xpc_field(msg+32,"bundlePath");
                        const uint8_t *facility = ios_xpc_field(msg+32,"facilityID");
                        const char proxy[] = "com.apple.frontboardservices.system-app-proxy";
                        if (!facility || read_le32(facility) != 0x9000 || read_le32(facility+4) != sizeof proxy ||
                            memcmp(facility+8,proxy,sizeof proxy) || !op || read_le32(op) != 0x3000 ||
                            read_le64(op+4) || !path || read_le32(path) != 0x9000) break;
                        uint32_t len = read_le32(path+4), voucher = read_le32(msg+16);
                        if (!len || memchr(path+8,0,len) != path+8+len-1 ||
                            (voucher && !ios_is_voucher(voucher))) break;
                        char *bundle = strdup((const char *)path+8);
                        uint32_t notification[] = {18u<<8,24,0,port,0,71};
                        if (!bundle || ios_enqueue_message64(port,notification,sizeof notification)) {
                            free(bundle);
                            break;
                        }
                        struct ios_port *client = &ios_ports[(dest>>8)-1];
                        free(client->ui_app_bundle_path);
                        client->ui_app_bundle_path = bundle;
                        if (voucher && msg[2] == 17) ios_ports[(voucher>>8)-1].send_refs--;
                    } else if (ios_frontboard_connect(msg,regs[2], service == ios_systemapp_service)) break;
                    regs[0] = 0;
                    return 0;
                }
                if (ios_processinfo_service && ios_ports[(dest>>8)-1].xpc_service == ios_processinfo_service &&
                    id == 0x10000000 && regs[2] >= 60 && read_le32(msg+24) == 1 &&
                    msg[38] == 17 && !msg[39] && read_le32(msg+40) == 0x58504321 &&
                    read_le32(msg+44) == 5 && read_le32(msg+48) == 0xf000 &&
                    ios_xpc_extent(msg+48, regs[2]-48) == regs[2]-48) {
                    const uint8_t *op = ios_xpc_field(msg+48, "message");
                    const uint8_t *ep = ios_xpc_field(msg+48, "endpoint");
                    uint32_t endpoint = read_le32(msg+28), voucher = read_le32(msg+16);
                    if (!op || read_le32(op) != 0x3000 || read_le64(op+4) != 12 ||
                        !ep || read_le32(ep) != 0x12000 || !ios_port_is(endpoint, IOS_RECEIVE) ||
                        !ios_ports[(endpoint>>8)-1].send_refs || (bits & 0xff00ffff) != 0x80001513 ||
                        !ios_port_is(port, IOS_RECEIVE) || (voucher && !ios_is_voucher(voucher))) break;
                    /* A standalone process publishes its workspace endpoint. The
                     * server releases the unused reply right after delivery. */
                    uint32_t notification[] = {18u<<8,24,0,port,0,71};
                    if (ios_enqueue_message64(port, notification, sizeof notification)) break;
                    ios_workspace_endpoint = endpoint;
                    ios_ports[(endpoint>>8)-1].send_refs--;
                    if (voucher && ((bits>>16)&255) == 17) ios_ports[(voucher>>8)-1].send_refs--;
                    regs[0] = 0;
                    return 0;
                }
                if (ios_gestalt_service && ios_ports[(dest >> 8)-1].xpc_service == ios_gestalt_service && id == 0x10000000) {
                    if (ios_gestalt_request(msg, regs[2])) break;
                    regs[0] = 0;
                    return 0;
                }
                if (ios_preferences_service && ios_ports[(dest >> 8)-1].xpc_service == ios_preferences_service && id == 0x10000000) {
                    if (ios_preferences_request(msg, regs[2])) break;
                    regs[0] = 0;
                    return 0;
                }
                uint32_t args[] = {0, regs[1], regs[2], 0, 0, regs[5]};
                if (ios_service_send(args, msg)) {
                    /* No daemon of this machine serves the name. launchd would queue a one-way message
                     * for a job that never starts; the sender sees the send succeed and no reply. */
                    if ((regs[1] & 3) != 1) break;
                    if (trace) fprintf(stderr, "[ios] %s: message id=%u to an unserved service %#x (peer of %#x, executable %s) dropped\n", ios_proc_comm, id, dest,
                                       ios_ports[(dest>>8)-1].xpc_service, ios_ports[(dest>>8)-1].service_executable ? ios_ports[(dest>>8)-1].service_executable : "-");
                    regs[0] = 0;
                    return 0;
                }
                regs[0] = args[0];
                return 0;
            }
            if (regs[1] == 1 && (id == 70013 || id == 70014) &&
                ios_port_is(dest, IOS_HID_CLIENT) && regs[2] == 24 && !port &&
                (bits & 0xffff) == 19) {
                struct ios_port *client = &ios_ports[(dest>>8)-1];
                client->hid_queue_started = client->hid_queue_entry && id == 70013;
                regs[0] = 0;
                return 0;
            }
            if (regs[1] == 1 && id == 70002 && ios_port_is(dest, IOS_HID_CLIENT) &&
                regs[2] == 56 && !port && read_le32(msg+24) == 1 &&
                read_le32(msg+36) == 0x01000100 && read_le32(msg+40) == read_le32(msg+52)) {
                uint32_t length = read_le32(msg+52);
                const char *data = arm_exec_a64_image_pointer(read_le64(msg+28), length, 1);
                plist_t number = NULL;
                if (length && data) plist_from_memory(data, length, &number, NULL);
                if (number && plist_get_node_type(number) == PLIST_UINT) {
                    uint64_t token = 0;
                    char key[32];
                    plist_get_uint_val(number, &token);
                    snprintf(key, sizeof key, "%llu", (unsigned long long)token);
                    plist_t matches = ios_ports[(dest>>8)-1].hid_matches;
                    if (matches && plist_dict_get_item(matches,key)) plist_dict_remove_item(matches,key);
                }
                plist_free(number);
                regs[0] = 0;
                return 0;
            }
            /* io_hideventsystem_clear_service_cache is one-way. The host
             * currently retains no per-client cached service objects. */
            if (regs[1] == 1 && id == 70003 && ios_port_is(dest, IOS_HID_CLIENT) &&
                regs[2] == 24 && !port && (bits & 0xffff) == 19) {
                regs[0] = 0;
                return 0;
            }
            if (regs[1] != 3 || !ios_port_is(port, IOS_REPLY) || port != regs[4]) break;
            if (ios_statusbar_service && dest == ios_statusbar_service && id == 33000 &&
                regs[2] == 40 && (bits >> 31) && read_le32(msg+24) == 1 &&
                read_le32(msg+36) == (20u << 16)) {
                /* UIStatusBarAddClient makes a send right from the client's
                 * receive right. Registrations are unique per Mach port. */
                uint32_t name = read_le32(msg+28);
                if (!ios_port_is(name,IOS_RECEIVE) && !ios_port_is(name,IOS_REPLY)) {
                    regs[0] = 0x1000000a;
                    return 0;
                }
                uint32_t reply[] = {18u<<8,36,0,port,0,33100,0,1,0,0,8};
                if (regs[3] < sizeof reply) { regs[0] = 0x10004004; return 0; }
                void *out = arm_exec_a64_image_pointer(regs[0],sizeof reply,2);
                if (!out) { regs[0] = 0x10004008; return 0; }
                struct ios_port *client = &ios_ports[(name>>8)-1];
                client->make_send_count++;
                client->statusbar_client = 1;
                memcpy(out,reply,sizeof reply);
                regs[0] = 0;
                return 0;
            }
            if (ios_statusbar_service && dest == ios_statusbar_service &&
                ((regs[2] == 24 && (id == 33011 || id == 33012)) ||
                 (regs[2] == 36 && (id == 33014 || id == 33015)))) {
                uint32_t reply[16] = {18u<<8,40,0,port,0,id+100,0,1};
                size_t size = id == 33011 ? 64 : id == 33015 ? 56 : 48;
                if (regs[3] < size) { regs[0] = 0x10004004; return 0; }
                void *out = arm_exec_a64_image_pointer(regs[0],size,2);
                if (!out) { regs[0] = 0x10004008; return 0; }
                if (id == 33011) {
                    /* UIStatusBarServerThread begins with a zeroed requested-data
                     * record. With no publishers its 0xa24 bytes pass through. */
                    uint64_t data = arm_exec_a64_image_allocate(0,16384,16383,3,1);
                    if (!data) { regs[0] = 0x10004005; return 0; }
                    reply[0] |= 0x80000000;
                    reply[1] = 56;
                    reply[6] = 1;
                    memcpy(reply+7,&data,8);
                    reply[9] = 0x01000100;
                    reply[10] = reply[13] = 0xa24;
                    reply[12] = 1;
                }
                if (id == 33015) {
                    /* No double-height publisher: one NUL byte of UTF-8. */
                    reply[1] = 48;
                    reply[10] = 1;
                }
                reply[size/4-1] = 8;
                memcpy(out,reply,size);
                regs[0] = 0;
                return 0;
            }
            if (ios_display_service && dest == ios_display_service && regs[2] == 24 &&
                (id == 6001000 || id == 6001005)) {
                uint32_t reply[15] = {0};
                unsigned bytes = ios_display_reply(id, port, reply);
                if (regs[3] < bytes) { regs[0] = 0x10004004; return 0; }
                void *out = arm_exec_a64_image_pointer(regs[0], bytes, 2);
                if (!out) { regs[0] = 0x10004008; return 0; }
                memcpy(out, reply, bytes);
                regs[0] = 0;
                return 0;
            }
            if (id == 70010 && ios_port_is(dest, IOS_HID_CLIENT) && regs[2] == 56 &&
                read_le32(msg+24) == 1 && read_le32(msg+36) == 0x01000100 && read_le32(msg+40) == read_le32(msg+52)) {
                /* An event-system client property (a serialized dictionary, such as PreserveTimestamp, which
                 * keeps the source timestamps of events it receives). The host stamps events as it delivers them
                 * and has no per-client filtering, so the dictionary is accepted as given. */
                uint32_t reply[] = {18u << 8, 36, 0, port, 0, id+100, 0, 1, 0};
                if (regs[3] < sizeof reply) { regs[0] = 0x10004004; return 0; }
                void *out = arm_exec_a64_image_pointer(regs[0], sizeof reply, 2);
                if (!out) { regs[0] = 0x10004008; return 0; }
                memcpy(out, reply, sizeof reply);
                regs[0] = 0;
                return 0;
            }
            if (id == 70012 && ios_port_is(dest, IOS_HID_CLIENT) &&
                regs[2] == 52 && read_le32(msg+24) == 1 && msg[38] == 20 && !msg[39]) {
                uint32_t notify = read_le32(msg+28);
                int32_t capacity = (int32_t)read_le32(msg+48);
                uint32_t reply[] = {0x80001200,40,0,port,0,id+100,1,0,0,17u<<16,0,8};
                if (regs[3] < sizeof reply) { regs[0] = 0x10004004; return 0; }
                void *out = arm_exec_a64_image_pointer(regs[0], sizeof reply, 2);
                if (!out) { regs[0] = 0x10004008; return 0; }
                if (notify && !ios_port_is(notify, IOS_RECEIVE)) break;
                if (capacity > 0) {
                    uint64_t extent = ((uint64_t)capacity + 40 + 16383) & ~UINT64_C(16383);
                    int fd = memfd_create("IOHIDEventQueue", MFD_CLOEXEC);
                    if (fd >= 0 && !ftruncate(fd, extent) &&
                        pwrite(fd, &capacity, sizeof capacity, 0) == sizeof capacity)
                        reply[7] = ios_port_acquire(IOS_MEMORY_ENTRY);
                    if (reply[7]) {
                        struct ios_port *entry = &ios_ports[(reply[7]>>8)-1];
                        entry->backing_fd_plus_one = fd+1;
                        entry->memory_size = extent;
                        entry->memory_protection = 3;
                    } else if (fd >= 0) close(fd);
                }
                struct ios_port *client = &ios_ports[(dest>>8)-1];
                client->hid_queue_started = 0;
                client->hid_queue_entry = reply[7];
                client->hid_queue_notify = notify;
                memcpy(out, reply, sizeof reply);
                regs[0] = 0;
                return 0;
            }
            if (id == 70001 && ios_port_is(dest, IOS_HID_CLIENT) && regs[2] == 56 &&
                read_le32(msg+24) == 1 && read_le32(msg+36) == 0x01000100 &&
                read_le32(msg+40) == read_le32(msg+52)) {
                struct ios_port *client = &ios_ports[(dest>>8)-1];
                uint32_t length = read_le32(msg+52);
                plist_t match = NULL;
                if (length) {
                    const char *data = arm_exec_a64_image_pointer(read_le64(msg+28), length, 1);
                    if (!data) break;
                    plist_from_memory(data, length, &match, NULL);
                    if (!match) break;
                } else match = plist_new_dict();
                /* Retain each matching subscription under its serialized numeric
                 * notification ID. No service records exist before HID attachment. */
                uint32_t reply[] = {0x80001200,76,0,port,0,id+100,2,
                    0,0,0x01000100,0, 0,0,0x01000100,0, 0,1,0,0,0,8};
                void *out = regs[3] >= sizeof reply ? arm_exec_a64_image_pointer(regs[0],sizeof reply,2) : NULL;
                if (!out) {
                    plist_free(match);
                    regs[0] = regs[3] < sizeof reply ? 0x10004004 : 0x10004008;
                    return 0;
                }
                uint64_t token = client->hid_next_match+1, address = 0;
                plist_t number = plist_new_uint(token);
                char *bytes = NULL;
                plist_to_bin(number, &bytes, &length);
                plist_free(number);
                if (!client->hid_matches) client->hid_matches = plist_new_dict();
                if (!client->hid_matches || !bytes || ios_vm_allocate64(&address,length,0,1,3)) {
                    plist_free(match);
                    plist_mem_free(bytes);
                    break;
                }
                char key[32];
                snprintf(key, sizeof key, "%llu", (unsigned long long)token);
                plist_dict_set_item(client->hid_matches, key, match);
                client->hid_next_match = token;
                memcpy((void *)(uintptr_t)address, bytes, length);
                plist_mem_free(bytes);
                memcpy(reply+7, &address, sizeof address);
                reply[10] = reply[17] = length;
                memcpy(out, reply, sizeof reply);
                regs[0] = 0;
                return 0;
            }
            if (id == 70000 && ios_hid_service && dest == ios_hid_service &&
                regs[2] == 104 && read_le32(msg+24) == 4 &&
                ios_port_is(read_le32(msg+28), IOS_TASK) && msg[38] == 19 &&
                msg[39] == 0 && msg[82] == 17 && msg[83] == 0) {
                uint32_t event_port = read_le32(msg+72);
                if (!ios_port_is(event_port, IOS_RECEIVE) || !ios_ports[(event_port>>8)-1].send_refs) break;
                plist_t dictionaries[2] = {NULL, NULL};
                unsigned i = 0;
                for (; i < 2; i++) {
                    const uint8_t *d = msg+40+16*i;
                    uint32_t size = read_le32(d+12);
                    if (read_le32(d+8) != 0x01000100 || size != read_le32(msg+96+4*i)) break;
                    if (!size) continue;
                    const char *data = arm_exec_a64_image_pointer(read_le64(d), size, 1);
                    if (!data) break;
                    plist_from_memory(data, size, &dictionaries[i], NULL);
                    if (!dictionaries[i]) break;
                }
                uint32_t reply[] = {0x80001200, 40, 0, port, 0, id+100, 1, 0, 0, 17u<<16, 0, 8};
                void *out = regs[3] >= sizeof reply ? arm_exec_a64_image_pointer(regs[0], sizeof reply, 2) : NULL;
                if (i == 2 && out) reply[7] = ios_port_acquire(IOS_HID_CLIENT);
                if (!reply[7]) {
                    plist_free(dictionaries[0]); plist_free(dictionaries[1]);
                    if (i != 2) break;
                    if (out) break;
                    regs[0] = regs[3] < sizeof reply ? 0x10004004 : 0x10004008;
                    return 0;
                }
                struct ios_port *client = &ios_ports[(reply[7]>>8)-1];
                client->hid_event_port = event_port;
                client->hid_client_type = read_le32(msg+92);
                client->hid_attributes = dictionaries[0];
                client->hid_properties = dictionaries[1];
                ios_ports[(event_port>>8)-1].send_refs--;
                memcpy(out, reply, sizeof reply);
                regs[0] = 0;
                return 0;
            }
            if (id == 2816 && (ios_port_is(dest, IOS_SURFACE_CLIENT) || ios_port_is(dest, IOS_FRAMEBUFFER_CLIENT) || ios_port_is(dest, IOS_ACCELERATOR_CLIENT) || ios_port_is(dest, IOS_ACCELERATOR_SHARED_CLIENT)) &&
                bits == 0x1513 && regs[2] == 24) {
                uint32_t reply[] = {18u<<8, 36, 0, port, 0, id+100, 0, 1, 0, 0, 8};
                if (regs[3] < sizeof reply) { regs[0] = 0x10004004; return 0; }
                void *out = arm_exec_a64_image_pointer(regs[0], sizeof reply, 2);
                if (!out) { regs[0] = 0x10004008; return 0; }
                struct ios_port *client = &ios_ports[(dest >> 8)-1];
                if (client->kind == IOS_ACCELERATOR_CLIENT && client->memory_base) {
                    ios_vm_unmap64(client->memory_base, 16384);
                    client->memory_base = 0;
                }
                while (client->surfaces) ios_release_surface(&client->surfaces);
                while (client->buffers) ios_release_gpu_buffer(&client->buffers);
                client->shared_wake_port = 0;
                client->shared_callback = client->shared_refcon = 0;
                client->client_closed = 1;
                memcpy(out, reply, sizeof reply);
                regs[0] = 0;
                return 0;
            }
            if (trace && id == 2866 && regs[2] >= 56) {
                unsigned count = read_le32(msg+48);
                if (count <= 8 && regs[2] >= 56+8*count) {
                    fprintf(stderr, "[ios] async IOConnect selector=%u wake=%#x references=%u",
                            read_le32(msg+52+8*count), read_le32(msg+28), count);
                    for (unsigned j=0; j<count; j++)
                        fprintf(stderr, " %#llx", (unsigned long long)read_le64(msg+52+8*j));
                    fputc('\n', stderr);
                }
            }
            if (id == 2866 && ios_port_is(dest, IOS_ACCELERATOR_SHARED_CLIENT) &&
                bits == 0x80001513 && regs[2] == 128 && read_le32(msg+24) == 1 &&
                read_le32(msg+36) == (20u<<16) && read_le32(msg+48) == 3 &&
                read_le32(msg+76) == 11 && !read_le32(msg+80) && !read_le32(msg+84) &&
                !read_le64(msg+96) && !read_le32(msg+104) && !read_le32(msg+108) &&
                !read_le64(msg+120)) {
                uint32_t wake = read_le32(msg+28);
                struct ios_port *client = &ios_ports[(dest>>8)-1];
                uint32_t reply[] = {18u<<8,52,0,port,0,id+100,0,1,0,0,0,0,0,0,8};
                if (client->client_closed || !ios_port_is(wake,IOS_RECEIVE)) {
                    reply[1] = 36;
                    reply[8] = client->client_closed ? 0xe00002cd : 0xe00002c2;
                    reply[10] = 8;
                }
                unsigned bytes = reply[1]+8;
                if (regs[3] < bytes) { regs[0] = 0x10004004; return 0; }
                void *out = arm_exec_a64_image_pointer(regs[0],bytes,2);
                if (!out) { regs[0] = 0x10004008; return 0; }
                if (!reply[8]) {
                    client->shared_wake_port = wake;
                    client->shared_callback = read_le64(msg+60);
                    client->shared_refcon = read_le64(msg+68);
                }
                memcpy(out,reply,bytes);
                regs[0] = 0;
                return 0;
            }
            if (id == 2865 && bits == 0x1513 && ios_port_is(dest,IOS_SURFACE_CLIENT) &&
                regs[2] >= 84 && (read_le32(msg+32) <= 3 || read_le32(msg+32) == 14 || read_le32(msg+32) == 15) &&
                !ios_surface_method(&ios_ports[(dest>>8)-1],port,msg,regs)) return 0;
            if (trace && id == 2865 && regs[2] >= 40) {
                fprintf(stderr, "[ios] IOConnect method selector=%u scalars=%u request=%llu bytes\n",
                        read_le32(msg+32), read_le32(msg+36), (unsigned long long)regs[2]);
            }
            if (trace && id == 2865 && ios_port_is(dest, IOS_ACCELERATOR_SHARED_CLIENT) &&
                regs[2] == 172 && !read_le32(msg+32) && read_le32(msg+40) == 88) {
                fprintf(stderr,"[ios] GPU resource arguments");
                for (unsigned off=44; off<132; off+=4) fprintf(stderr," %08x",read_le32(msg+off));
                fputc('\n',stderr);
            }
            if (id == 2865 && bits == 0x1513 && ios_port_is(dest, IOS_ACCELERATOR_SHARED_CLIENT) &&
                ((regs[2] == 172 && !read_le32(msg+32) && !read_le32(msg+36) &&
                  read_le32(msg+40) == 88 && (!read_le32(msg+44) || read_le32(msg+44) == 0x80)) ||
                 (regs[2] == 92 && (read_le32(msg+32) == 1 || read_le32(msg+32) == 5) && read_le32(msg+36) == 1 &&
                  !read_le32(msg+48)))) {
                struct ios_port *client = &ios_ports[(dest>>8)-1];
                uint32_t selector = read_le32(msg+32);
                uint32_t length = selector == 0 ? 56 : selector == 5 ? 16 : 0;
                uint32_t reply[29] = {18u<<8,52+length,0,port,0,id+100,0,1,0,length};
                uint32_t error = client->client_closed ? 0xe00002cd : 0;
                if (regs[3] < reply[1]+8) { regs[0] = 0x10004004; return 0; }
                void *out = arm_exec_a64_image_pointer(regs[0],reply[1]+8,2);
                if (!out) { regs[0] = 0x10004008; return 0; }
                if (!error && read_le32(msg+regs[2]-24) < length) error = 0xe00002c2;
                if (!error && selector == 0) {
                    uint32_t size = read_le32(msg+44+0x44);
                    uint64_t rounded = ((uint64_t)size+16383) & ~UINT64_C(16383);
                    struct ios_gpu_buffer *buffer = NULL, *parent = NULL;
                    int external = read_le32(msg+44) == 0x80;
                    uint64_t data = read_le64(msg+44+0x30);
                    uint64_t backing = read_le64(msg+44+0x38);
                    uint32_t parent_id = read_le32(msg+44+0x48);
                    if (external && parent_id) {
                        parent = client->buffers;
                        while (parent && parent->id != parent_id) parent = parent->next;
                    }
                    /* The size covers the backing span; the data pointer lies inside it. */
                    if (external && (!arm_exec_a64_image_pointer(backing,size,1) ||
                        data < backing || data-backing >= size || (parent_id && (!parent || backing < parent->data ||
                        size > parent->size || backing-parent->data > parent->size-size)))) error = 0xe00002c2;
                    else if (!size) error = 0xe00002c2;
                    else if (rounded > ios_a7_memory_size || client->last_buffer_id == UINT32_MAX ||
                             !(buffer = calloc(1,sizeof *buffer))) error = 0xe00002bd;
                    else {
                        /* A7 has unified memory. Keep client-shared state outside the buffer bytes. */
                        buffer->length = external ? 16384 : rounded+16384;
                        if (ios_vm_allocate64(&buffer->base,buffer->length,0,1,3)) {
                            free(buffer);
                            error = 0xe00002bd;
                        } else {
                            uint64_t state = buffer->base + buffer->length-16384;
                            buffer->data = external ? data : buffer->base;
                            buffer->size = size;
                            buffer->id = ++client->last_buffer_id;
                            buffer->references = 1;
                            buffer->parent = parent;
                            uint64_t trace_id = ((uint64_t)dest<<32) | buffer->id;
                            buffer->allocation = parent ? parent->allocation : trace_id;
                            if (parent) parent->references++;
                            uint64_t addresses[] = {buffer->data, external ? 0 : buffer->data,
                                                    state,state+0x108,0,rounded,trace_id};
                            uint32_t resource_info[] = {buffer->id, read_le32(msg+44)};
                            memcpy(arm_exec_a64_image_pointer(state+0x100,sizeof resource_info,2),
                                   resource_info,sizeof resource_info);
                            memcpy(reply+10,addresses,sizeof addresses);
                            if (trace) fprintf(stderr,"[ios] GPU resource reply id=%u ext=%d size=%u data=%#llx state=%#llx\n",buffer->id,external,size,(unsigned long long)buffer->data,(unsigned long long)state);
                            buffer->next = client->buffers;
                            client->buffers = buffer;
                        }
                    }
                } else if (!error) {
                    struct ios_gpu_buffer **slot = &client->buffers;
                    while (*slot && (*slot)->id != read_le64(msg+40)) slot = &(*slot)->next;
                    if (!*slot) error = 0xe00002c2;
                    else if (selector == 1) ios_release_gpu_buffer(slot);
                    else {
                        /* One backing allocation for a linear buffer, no auxiliary allocation. */
                        memcpy(reply+10,&(*slot)->allocation,sizeof (*slot)->allocation);
                    }
                }
                if (error) { reply[1] = 36; reply[8] = error; reply[9] = 0; }
                reply[reply[1]/4+1] = 8;
                memcpy(out,reply,reply[1]+8);
                regs[0] = 0;
                return 0;
            }
            if (id == 2865 && (ios_port_is(dest, IOS_ACCELERATOR_CLIENT) || ios_port_is(dest, IOS_ACCELERATOR_SHARED_CLIENT) || ios_port_is(dest, IOS_SURFACE_CLIENT)) && bits == 0x1513 &&
                regs[2] == 84 && !read_le32(msg+36) &&
                !read_le32(msg+40) && !read_le64(msg+52) && !read_le64(msg+76)) {
                uint32_t selector = read_le32(msg+32);
                uint32_t length;
                if (ios_port_is(dest, IOS_SURFACE_CLIENT)) {
                    if (selector != 13) break;
                    length = 20;
                } else if (ios_port_is(dest, IOS_ACCELERATOR_SHARED_CLIENT)) {
                    if (selector != 8) break;
                    length = 8;
                } else switch (selector) {
                    case 0: length = 40; break;
                    case 2: length = 600; break;
                    case 5:
                    case 7: length = 24; break;
                    case 11: length = 136; break;
                    default: length = 0; break;
                }
                if (!length) break;
                struct ios_port *client = &ios_ports[(dest >> 8)-1];
                uint32_t reply[165] = {18u<<8, 52+length, 0, port, 0, id+100, 0, 1, 0, length};
                uint32_t error = client->client_closed ? 0xe00002cd :
                                 read_le32(msg+60) < length ? 0xe00002c2 : 0;
                uint32_t bytes = error ? 44 : reply[1]+8;
                if (regs[3] < bytes) { regs[0] = 0x10004004; return 0; }
                void *out = arm_exec_a64_image_pointer(regs[0], bytes, 2);
                if (!out) { regs[0] = 0x10004008; return 0; }
                if (!error && selector == 2 && !client->memory_base &&
                    ios_vm_allocate64(&client->memory_base, 16384, 0, 1, 1)) error = 0xe00002bd;
                if (!error && selector == 5 && !ios_accelerator_trace_page &&
                    ios_vm_allocate64(&ios_accelerator_trace_page, 16384, 0, 1, 1)) error = 0xe00002bd;
                if (error) {
                    reply[1] = 36;
                    reply[8] = error;
                    reply[9] = 0;
                } else if (selector == 0) {
                    /* AGX uses unified memory. Its working set limit is two
                       thirds of physical memory, rounded up to a guest page. */
                    uint64_t limit = (2 * (ios_a7_memory_size / 3) + 16383) & ~UINT64_C(16383);
                    reply[10] = 0x300;
                    memcpy(reply+18, &limit, sizeof limit);
                } else if (selector == 8) {
                    /* IOAccelSharedGetGlobalTraceObjectID, unique for this client. */
                    reply[10] = dest;
                } else if (selector == 7) {
                    /* AGX G3 B0 has four clusters in one group of four. */
                    reply[10] = 1;
                    reply[11] = 3;
                    reply[12] = 4;
                    reply[15] = 1;
                } else if (selector == 11) {
                    /* AGX command buffer pools, in driver order: vertex,
                       fragment, then transfer. Sizes are in bytes. */
                    static const uint32_t pool_limits[] = {
                        0x100000, 0x100000, 0x80000, 0x80000, 0x4100000,
                        0x80000, 0x80000, 0x4100000, 0xc0000, 0x80000, 0x100000
                    };
                    for (unsigned i = 0; i < sizeof pool_limits / sizeof pool_limits[0]; i++) {
                        reply[10 + 3*i] = 16384;
                        reply[11 + 3*i] = pool_limits[i];
                        reply[12 + 3*i] = i < 5 ? 1 : 4;
                    }
                } else if (selector == 13) {
                    /* IOSurfaceRoot returns row/offset alignment masks and the
                       maximum width, height and bytes per row. A7 cache lines are 64 bytes. */
                    reply[10] = reply[11] = 63;
                    reply[12] = reply[13] = reply[14] = INT32_MAX;
                } else if (selector == 5) {
                    /* IOAccelDeviceGetGlobalTraceObjectID and the shared trace flags. */
                    reply[10] = dest;
                    memcpy(reply+12, &ios_accelerator_trace_page, sizeof ios_accelerator_trace_page);
                    reply[14] = 16384;
                } else {
                    /* A serial command queue uses one completion stamp. */
                    reply[12] = 4;
                    reply[13] = 4;
                    memcpy(reply+10, &client->memory_base, 8);
                    reply[15] = 1;
                    memcpy(reply+16, "IOAccelDeviceTestEventFast", sizeof "IOAccelDeviceTestEventFast");
                }
                reply[reply[1]/4+1] = 8;
                memcpy(out, reply, reply[1]+8);
                regs[0] = 0;
                return 0;
            }
            if ((id == 3228 && regs[2] == 36) || (id == 3229 && regs[2] == 44)) {
                /* mach_port_get_context / mach_port_set_context on a receive right. */
                uint32_t name = read_le32(msg+32), index = name >> 8, error = 0;
                if (bits != 0x1513 || !ios_port_is(dest, IOS_TASK)) break;
                if ((name & 255) != 3 || !index || index > ios_port_count ||
                    ios_ports[index-1].kind == IOS_PORT_UNUSED) error = 15;
                else if (!ios_port_is(name, IOS_RECEIVE) && !ios_port_is(name, IOS_REPLY)) error = 17;
                uint32_t reply[] = {18u<<8, 44, 0, port, 0, id+100, 0, 1, error, 0, 0, 0, 8};
                if (!error && id == 3228) {
                    memcpy(reply+9, &ios_ports[index-1].context, 8);
                } else if (!error) {
                    ios_ports[index-1].context = read_le64(msg+36);
                    reply[1] = 36;
                    reply[9] = 0;
                    reply[10] = 8;
                } else {
                    reply[1] = 36;
                    reply[9] = 0;
                    reply[10] = 8;
                }
                unsigned bytes = reply[1]+8;
                if (regs[3] < bytes) { regs[0] = 0x10004004; return 0; }
                void *out = arm_exec_a64_image_pointer(regs[0], bytes, 2);
                if (!out) { regs[0] = 0x10004008; return 0; }
                if (reply[1] == 44) { reply[11] = 0; reply[12] = 8; }
                memcpy(out, reply, bytes);
                regs[0] = 0;
                return 0;
            }
            if (id == 2865 && bits == 0x1513 && regs[2] == 100 &&
                (ios_port_is(dest, IOS_ACCELERATOR_SHARED_CLIENT) || ios_port_is(dest, IOS_ACCELERATOR_CLIENT)) &&
                read_le32(msg+32) == 4 && read_le32(msg+36) == 2 && !read_le32(msg+56) &&
                read_le32(msg+80) >= 1) {
                /* IOAccelResourceSetPurgeable(resource, state): the previous state comes back as one
                 * scalar. Unified memory never discards a resource, so it stays non-volatile. */
                struct ios_port *client = &ios_ports[(dest>>8)-1];
                struct ios_gpu_buffer *buffer = client->buffers;
                while (buffer && buffer->id != read_le64(msg+40)) buffer = buffer->next;
                uint32_t error = client->client_closed ? 0xe00002cd : !buffer ? 0xe00002c2 : 0;
                uint64_t previous = 0;
                uint32_t reply[17] = {18u<<8, error ? 36 : 60, 0, port, 0, id+100, 0, 1, error, 0, 1};
                if (error) { reply[9] = 0; reply[10] = 8; }
                else { memcpy(reply+11, &previous, 8); reply[13] = reply[14] = 0; reply[15] = 0; reply[16] = 8; }
                unsigned bytes = reply[1]+8;
                if (regs[3] < bytes) { regs[0] = 0x10004004; return 0; }
                void *out = arm_exec_a64_image_pointer(regs[0], bytes, 2);
                if (!out) { regs[0] = 0x10004008; return 0; }
                memcpy(out, reply, bytes);
                regs[0] = 0;
                return 0;
            }
            if (id == 2865 && ios_port_is(dest, IOS_KEYSTORE_CLIENT) && bits == 0x1513 && regs[2] >= 84) {
                /* io_connect_method: selector, scalar_in[], inband_in[], ool_in, ool_in_size,
                 * inband_out cap, scalar_out cap, ool_out, ool_out_size. */
                uint32_t nsin = read_le32(msg+36), end = regs[2];
                uint64_t sin[16], sout[16];
                if (nsin > 16 || 40+8*nsin+4 > end) break;
                for (unsigned i = 0; i < nsin; i++) sin[i] = read_le64(msg+40+8*i);
                uint32_t p = 40+8*nsin, in_len = read_le32(msg+p);
                const uint8_t *in = msg+p+4;
                p += 4 + ((in_len+3) & ~3u);
                if (in_len > 4096 || p+40 > end) break;
                uint64_t ool_in = read_le64(msg+p), ool_in_size = read_le64(msg+p+8);
                uint32_t out_cap = read_le32(msg+p+16), nsout = read_le32(msg+p+20);
                uint64_t ool_out = read_le64(msg+p+24), ool_out_size = read_le64(msg+p+32);
                if (ool_in_size) {
                    in = arm_exec_a64_image_pointer(ool_in, ool_in_size, 1);
                    in_len = ool_in_size;
                    if (!in || ool_in_size > UINT32_MAX) { regs[0] = 0x1000000c; return 0; }
                }
                uint8_t *obuf = ool_out_size ? arm_exec_a64_image_pointer(ool_out, ool_out_size, 2) : NULL;
                uint8_t inband[4096];
                if (ool_out_size) out_cap = ool_out_size;
                else if (out_cap > sizeof inband) break;
                uint32_t out_len = out_cap;
                uint32_t kr = ios_keystore_method(read_le32(msg+32), sin, nsin, in, in_len, sout, &nsout,
                                                  obuf ? obuf : inband, &out_len);
                if (trace) fprintf(stderr, "[ios] AppleKeyStore selector=%u scalars=%u in=%u -> %#x out=%u\n",
                                   read_le32(msg+32), nsin, in_len, kr, out_len);
                uint32_t inband_n = kr || ool_out_size ? 0 : out_len;
                if (kr) nsout = 0;
                uint32_t size = 24+8+4+4+((inband_n+3) & ~3u)+4+8*nsout+8;
                uint8_t reply[24+8+4+4+4096+4+128+8+8] = {0};
                uint32_t head[] = {18u<<8, size, 0, port, 0, id+100, 0, 1, kr, inband_n};
                memcpy(reply, head, sizeof head);
                memcpy(reply+40, inband, inband_n);
                uint32_t q = 40+((inband_n+3) & ~3u);
                memcpy(reply+q, &nsout, 4);
                memcpy(reply+q+4, sout, 8*nsout);
                uint64_t osz = kr ? 0 : out_len;
                if (!ool_out_size) osz = 0;
                memcpy(reply+q+4+8*nsout, &osz, 8);
                uint32_t trailer[] = {0, 8};
                memcpy(reply+size, trailer, 8);
                if (regs[3] < size+8) { regs[0] = 0x10004004; return 0; }
                void *out = arm_exec_a64_image_pointer(regs[0], size+8, 2);
                if (!out) { regs[0] = 0x10004008; return 0; }
                memcpy(out, reply, size+8);
                regs[0] = 0;
                return 0;
            }
            if (id == 2865 && ios_port_is(dest, IOS_FRAMEBUFFER_CLIENT) && bits == 0x1513 &&
                regs[2] == 84 && !read_le32(msg+36) && !read_le32(msg+40) &&
                !read_le64(msg+52) && !read_le32(msg+60) && !read_le64(msg+76)) {
                uint32_t selector = read_le32(msg+32);
                uint32_t reply[19] = {18u<<8, 0, 0, port, 0, id+100, 0, 1};
                unsigned count;
                if (selector == 8) { /* IOMobileFramebufferGetDisplaySize */
                    count = 2;
                    struct ios_panel_extent panel = ios_panel_pixels();
                    reply[11] = panel.width;
                    reply[13] = panel.height;
                } else if (selector == 18) { /* IOMobileFramebufferIsMainDisplay */
                    count = 1;
                    reply[11] = 1;
                } else break;
                if (read_le32(msg+64) < count) break;
                reply[10] = count;
                reply[1] = 52 + count*8;
                reply[reply[1]/4+1] = 8;
                if (ios_ports[(dest >> 8)-1].client_closed) {
                    reply[1] = 36;
                    reply[8] = 0xe00002cd; /* kIOReturnNotOpen */
                    reply[9] = 0;
                    reply[10] = 8;
                }
                unsigned bytes = reply[1]+8;
                if (regs[3] < bytes) { regs[0] = 0x10004004; return 0; }
                void *out = arm_exec_a64_image_pointer(regs[0], bytes, 2);
                if (!out) { regs[0] = 0x10004008; return 0; }
                memcpy(out, reply, bytes);
                regs[0] = 0;
                return 0;
            }
            if (id == 2862 && (ios_port_is(dest, IOS_KEYSTORE) || ios_port_is(dest, IOS_SURFACE_ROOT) || ios_port_is(dest, IOS_FRAMEBUFFER) || ios_port_is(dest, IOS_ACCELERATOR)) && regs[2] == 80 &&
                bits == 0x80001513 && read_le32(msg+24) == 2 &&
                ios_port_is(read_le32(msg+28), IOS_TASK) && msg[38] == 19 && !msg[39] &&
                !read_le64(msg+40) && msg[51] == 1 && !read_le32(msg+52) &&
                !read_le32(msg+76)) {
                /* io_service_open_extended returns the user client, followed by NDR and IOReturn. */
                uint32_t reply[] = {0x80001200, 52, 0, port, 0, id+100, 1, 0, 0, 17u<<16,
                                    0, 1, 0, 0, 8};
                if (regs[3] < sizeof reply) { regs[0] = 0x10004004; return 0; }
                void *out = arm_exec_a64_image_pointer(regs[0], sizeof reply, 2);
                if (!out) { regs[0] = 0x10004008; return 0; }
                uint32_t type = read_le32(msg+64);
                if (trace) fprintf(stderr, "[ios] IOServiceOpen port=%#x type=%#x\n", dest, type);
                enum ios_port_kind client = IOS_PORT_UNUSED;
                if (ios_port_is(dest, IOS_SURFACE_ROOT) && !type) client = IOS_SURFACE_CLIENT;
                if (ios_port_is(dest, IOS_FRAMEBUFFER) && !type) client = IOS_FRAMEBUFFER_CLIENT;
                if (ios_port_is(dest, IOS_KEYSTORE) && !type) client = IOS_KEYSTORE_CLIENT;
                if (ios_port_is(dest, IOS_ACCELERATOR) && type == 1) client = IOS_ACCELERATOR_CLIENT;
                if (ios_port_is(dest, IOS_ACCELERATOR) && type == 2) client = IOS_ACCELERATOR_SHARED_CLIENT;
                if (client != IOS_PORT_UNUSED) {
                    reply[7] = ios_port_acquire(client);
                    if (!reply[7]) reply[12] = 0xe00002bd; /* kIOReturnNoMemory */
                } else reply[12] = 0xe00002c7; /* kIOReturnUnsupported */
                memcpy(out, reply, sizeof reply);
                regs[0] = 0;
                return 0;
            }
            if (id == 2884 && ios_port_is(dest, IOS_IO_MASTER) && bits == 0x80001513 && regs[2] >= 76) {
                /* io_service_add_notification_ool: the notification is an iterator that yields each service
                 * matching now or later. This device lists no such service (no battery, no peripherals), so
                 * the iterator is empty and its wake port is never signalled. */
                uint32_t reply[] = {0x80001200, 40, 0, port, 0, id+100, 1, 0, 0, 17u << 16, 0, 8};
                if (regs[3] < sizeof reply) { regs[0] = 0x10004004; return 0; }
                uint8_t *out = arm_exec_a64_image_pointer(regs[0], sizeof reply, 2);
                if (!out) { regs[0] = 0x10004008; return 0; }
                reply[7] = ios_port_acquire(IOS_IO_ITERATOR);
                if (!reply[7]) break;
                ios_ports[(reply[7] >> 8)-1].iterator_service = IOS_PORT_UNUSED;
                memcpy(out, reply, sizeof reply);
                regs[0] = 0;
                return 0;
            }
            if (((id == 2880 || id == 2881) && ios_port_is(dest, IOS_IO_MASTER)) ||
                (id == 2802 && ios_port_is(dest, IOS_IO_ITERATOR))) {
                if (bits != 0x1513) break;
                enum ios_port_kind service = IOS_PORT_UNUSED;
                if (id != 2802) {
                    /* One OSSymbol key and its OSString value in OSSerializeBinary. A matching
                     * dictionary of any other shape names no service this machine has. */
                    if (regs[2] < 56 || regs[2] > 4132 || read_le32(msg+32) != regs[2]-36 ||
                        read_le32(msg+36) != 0xd3 || read_le32(msg+40) != 0x81000001) goto no_service;
                    uint32_t tag = read_le32(msg+44), key_len = tag & 0xffffff;
                    if ((tag >> 24) != 8 || !key_len || key_len > regs[2]-52) goto no_service;
                    size_t pos = 48 + ((key_len+3) & ~3u);
                    const char *key = (const char *)msg+48;
                    if (pos+4 > regs[2] || memchr(key, 0, key_len) != key+key_len-1) goto no_service;
                    tag = read_le32(msg+pos);
                    uint32_t length = tag & 0xffffff;
                    const char *value = (const char *)msg+pos+4;
                    if ((tag >> 24) != 0x89 || regs[2] != pos+4+((length+3) & ~3u)) goto no_service;
                    if (luna_streq(key, "IONameMatch")) {
                        if (length == 17 && !memcmp(value, "IOCoreSurfaceRoot", length)) service = IOS_SURFACE_ROOT;
                    } else if (luna_streq(key, "IOProviderClass")) {
                        if (length == 13 && !memcmp(value, "IOSurfaceRoot", length)) service = IOS_SURFACE_ROOT;
                        else if (length == 19 && !memcmp(value, "IOMobileFramebuffer", length)) service = IOS_FRAMEBUFFER;
                        else if (length == 13 && !memcmp(value, "AppleKeyStore", length)) service = IOS_KEYSTORE;
                        else if (((length == 14 && !memcmp(value, "AGXAccelerator", length)) ||
                                  (length == 15 && !memcmp(value, "IOAcceleratorES", length)) ||
                                  (length == 19 && !memcmp(value, "AGXAcceleratorG3_B0", length))) && ios_has_a7_accelerator())
                            service = IOS_ACCELERATOR;
                    }
                    if (trace) fprintf(stderr, "[ios] %s %.*s\n", key, (int)length, value);
                } else if (regs[2] != 24) break;
                else service = ios_ports[(dest >> 8)-1].iterator_service;
                no_service:;
                uint32_t reply[] = {0x80001200, 40, 0, port, 0, id+100, 1, 0, 0, 17u << 16, 0, 8};
                if (regs[3] < sizeof reply) { regs[0] = 0x10004004; return 0; }
                uint8_t *out = arm_exec_a64_image_pointer(regs[0], sizeof reply, 2);
                if (!out) { regs[0] = 0x10004008; return 0; }
                if (id == 2881) {
                    reply[7] = ios_port_acquire(IOS_IO_ITERATOR);
                    if (!reply[7]) break;
                    ios_ports[(reply[7] >> 8)-1].iterator_service = service;
                } else if (service != IOS_PORT_UNUSED) {
                    reply[7] = ios_port_acquire(service);
                    if (!reply[7]) break;
                    if (id == 2802) ios_ports[(dest >> 8)-1].iterator_service = IOS_PORT_UNUSED;
                }
                memcpy(out, reply, sizeof reply);
                regs[0] = 0;
                return 0;
            }
            if (id == 2879 && (ios_port_is(dest, IOS_REGISTRY_ENTRY) || ios_port_is(dest, IOS_FRAMEBUFFER) || ios_port_is(dest, IOS_ACCELERATOR)) && bits == 0x1513 && regs[2] >= 60) {
                size_t offset = 32;
                const char *strings[2] = {NULL, NULL};
                for (unsigned i = 0; i < 2; i++) {
                    if (regs[2] - offset < 8) break;
                    uint32_t n = read_le32(msg + offset + 4);
                    if (!n || n > 128 || regs[2] - offset - 8 < ((n+3) & ~3u) ||
                        msg[offset+8+n-1]) break;
                    strings[i] = (const char *)msg + offset + 8;
                    offset += 8 + ((n+3) & ~3u);
                }
                if (!strings[1] || regs[2] != offset + 4 || (read_le32(msg+offset) & 1 && strings[0][0])) break;
                const char *key = strings[1];
                const uint8_t *node = ios_port_is(dest, IOS_REGISTRY_ENTRY) ?
                    ios_tree + ios_ports[(dest >> 8)-1].registry_offset : NULL;
                const uint8_t *prop = node ? node + 8 : NULL;
                uint32_t count = node ? read_le32(node) : 0, length = 0;
                const uint8_t *value = NULL;
                uint32_t value_tag = 0x8a000000; /* OSData */
                if (ios_port_is(dest, IOS_ACCELERATOR)) {
                    const char *string = NULL;
                    if (luna_streq(key, "IOGLESBundleName")) string = "AGXGLDriver";
                    else if (luna_streq(key, "MetalPluginName")) string = "AGXMetalA7";
                    else if (luna_streq(key, "MetalPluginClassName")) string = "AGXA7Device";
                    else if (luna_streq(key, "IOClass")) string = "AGXAcceleratorG3_B0";
                    else if (luna_streq(key, "IOMatchCategory")) string = "IOAcceleratorES";
                    else if (luna_streq(key, "IOProviderClass")) string = "AppleARMIODevice";
                    else if (luna_streq(key, "CFBundleIdentifier")) string = "com.apple.AGX";
                    if (string) {
                        value_tag = 0x89000000; /* OSString */
                        value = (const uint8_t *)string;
                        length = strlen(string);
                    }
                }
                /* ios_tree_walk validated every property in this node. */
                for (uint32_t i = 0; i < count; i++) {
                    length = read_le32(prop+32) & 0x7fffffff;
                    if (!strncmp((const char *)prop, key, 32) && strlen(key) <= 32) {
                        value = prop+36;
                        break;
                    }
                    prop += 36 + ((length+3) & ~3u);
                }
                uint32_t reply[] = {0x80001200, 56, 0, port, 0, id+100, 1,
                                    0, 0, 0x01000100, 0, 0, 1, 0, 0, 8};
                size_t bytes = value ? sizeof reply : 44;
                if (regs[3] < bytes) { regs[0] = 0x10004004; return 0; }
                void *out = arm_exec_a64_image_pointer(regs[0], bytes, 2);
                if (!out) { regs[0] = 0x10004008; return 0; }
                if (trace) fprintf(stderr, "[ios] registry property %s size=%u\n", key, value ? length : 0);
                if (value) {
                    uint64_t address = 0;
                    uint32_t size = 8 + ((length+3) & ~3u);
                    if (length > 0xffffff || ios_vm_allocate64(&address, size, 0, 1, 3)) break;
                    uint32_t header[] = {0xd3, value_tag | length};
                    uint8_t *data = (uint8_t *)(uintptr_t)address;
                    memcpy(data, header, 8);
                    memcpy(data+8, value, length);
                    memcpy(reply+7, &address, 8);
                    reply[10] = reply[13] = size;
                } else {
                    reply[0] = 18u << 8;
                    reply[1] = 36;
                    reply[6] = 0;
                    reply[7] = 1;
                    reply[8] = 0xe00002f0; /* kIOReturnNotFound */
                    reply[9] = 0;
                    reply[10] = 8;
                }
                memcpy(out, reply, bytes);
                regs[0] = 0;
                return 0;
            }
            if (id == 2809 && ios_port_is(dest, IOS_IO_MASTER) && bits == 0x1513 && regs[2] >= 44) {
                uint32_t count = read_le32(msg+36);
                const char *path = (const char *)msg+40;
                if (!count || count > 512 ||
                    regs[2] != 40 + ((count+3) & ~3u) || path[count-1]) break;
                uint32_t reply[] = {0x80001200, 40, 0, port, 0, id+100, 1, 0, 0, 17u << 16, 0, 8};
                if (regs[3] < sizeof reply) { regs[0] = 0x10004004; return 0; }
                uint8_t *out = arm_exec_a64_image_pointer(regs[0], sizeof reply, 2);
                if (!out) { regs[0] = 0x10004008; return 0; }
                reply[7] = ios_registry_lookup(path);
                if (trace) fprintf(stderr, "[ios] registry path %s port=%#x\n", path, reply[7]);
                memcpy(out, reply, sizeof reply);
                regs[0] = 0;
                return 0;
            }
            if (id == 2877 && ios_port_is(dest, IOS_IO_MASTER) &&
                regs[2] == 24 && read_le32(msg) == 0x1513) {
                /* io_server_version, XNU 3789 device_types.h */
                uint32_t reply[] = {18u << 8, 44, 0, port, 0, id + 100, 0, 1,
                                    0, 20150715, 0, 0, 8};
                if (regs[3] < sizeof reply) { regs[0] = 0x10004004; return 0; }
                msg = arm_exec_a64_image_pointer(regs[0], sizeof reply, 2);
                if (!msg) { regs[0] = 0x10004008; return 0; }
                memcpy(msg, reply, sizeof reply);
                regs[0] = 0;
                return 0;
            }
            if (read_le32(msg) == 0x1513 &&
                ((id == 205 && regs[2] == 24 && ios_port_is(dest, IOS_HOST)) ||
                 (id == 206 && regs[2] == 36 && ios_port_is(dest, IOS_HOST)) ||
                 (id == 3409 && regs[2] == 36 && ios_port_is(read_le32(msg+8), IOS_TASK)) ||
                 (id == 3418 && regs[2] == 40 && ios_port_is(read_le32(msg+8), IOS_TASK)))) {
                uint32_t arg = id == 205 ? 0 : read_le32(msg+32);
                uint32_t count = id == 3418 ? read_le32(msg+36) : 0;
                if ((id == 206 && arg > 1) || (id == 3418 && (arg > 2 || count > INT32_MAX))) break;
                uint32_t reply[] = {0x80001200, 40, 0, port, 0, id+100,
                                    1, 0, 0, 17u << 16, 0, 8};
                if (regs[3] < sizeof reply) { regs[0] = 0x10004004; return 0; }
                msg = arm_exec_a64_image_pointer(regs[0], sizeof reply, 2);
                if (!msg) { regs[0] = 0x10004008; return 0; }
                if (id == 3409) {
                    uint32_t special;
                    if (ios_task_special_port(arg, &special)) break;
                    reply[7] = special;
                } else {
                    reply[7] = ios_port_acquire(id == 205 ? IOS_IO_MASTER : id == 3418 ? IOS_SEMAPHORE :
                                                arg ? IOS_CALENDAR_CLOCK : IOS_SYSTEM_CLOCK);
                    if (!reply[7]) break;
                }
                if (id == 3418) {
                    ios_ports[(reply[7] >> 8)-1].semaphore_count = count;
                    ios_ports[(reply[7] >> 8)-1].semaphore_policy = arg;
                }
                memcpy(msg, reply, sizeof reply);
                regs[0] = 0;
                return 0;
            }
            if (ios_port_is(dest,IOS_RENDER_CLIENT) && id == 40200 && regs[2] == 24) {
                /* CASPing: the client waits until the server has processed earlier messages. */
                uint32_t reply[] = {18u<<8,36,0,port,0,40300,0,1,0,0,8};
                if (regs[3] < sizeof reply) { regs[0] = 0x10004004; return 0; }
                void *out = arm_exec_a64_image_pointer(regs[0],sizeof reply,2);
                if (!out) { regs[0] = 0x10004008; return 0; }
                memcpy(out,reply,sizeof reply);
                regs[0] = 0;
                return 0;
            }
            if (ios_port_is(dest,IOS_RENDER_CLIENT) && id == 40207 && regs[2] == 24) {
                /* CA::Render::Fence keeps the receive right in the server.
                 * An unused fence expires after ten seconds. */
                uint32_t reply[] = {0x80001200,40,0,port,0,40307,1,0,0,17u<<16,0,8};
                if (regs[3] < sizeof reply) { regs[0] = 0x10004004; return 0; }
                void *out = arm_exec_a64_image_pointer(regs[0],sizeof reply,2);
                if (!out) { regs[0] = 0x10004008; return 0; }
                reply[7] = ios_port_acquire(IOS_RENDER_FENCE);
                if (!reply[7]) { regs[0] = 0x1000000d; return 0; }
                struct ios_port *fence = &ios_ports[(reply[7]>>8)-1];
                fence->timer_armed = 1;
                fence->timer_deadline = ios_clock_ns(CLOCK_MONOTONIC) + UINT64_C(10000000000);
                if (fence->timer_deadline < ios_next_timer) ios_next_timer = fence->timer_deadline;
                memcpy(out,reply,sizeof reply);
                regs[0] = 0;
                return 0;
            }
            if (dest && dest == ios_render_service && id == 40203 && regs[2] == 96) {
                /* CASRegisterClientOptions transfers three port descriptors and
                 * a serialized options dictionary. The reply identifies the
                 * context both by its send right and by its numeric ID. */
                if (read_le32(msg+24) != 4 || read_le32(msg+36) != (19u << 16) ||
                    read_le32(msg+48) != (19u << 16) || read_le32(msg+60) != (19u << 16) ||
                    read_le32(msg+72) != 0x01000100 || read_le32(msg+76) != read_le32(msg+92))
                    break;
                uint32_t reply[16] = {0x80001200, 56, 0, port, 0, 40303, 1,
                                      0, 0, 17u << 16, 0, 1, 0, 0, 0, 8};
                if (regs[3] < sizeof reply) { regs[0] = 0x10004004; return 0; }
                void *out = arm_exec_a64_image_pointer(regs[0], sizeof reply, 2);
                if (!out) { regs[0] = 0x10004008; return 0; }
                uint32_t length = read_le32(msg+76);
                plist_t options = NULL;
                if (length) {
                    const char *data = arm_exec_a64_image_pointer(read_le64(msg+64), length, 1);
                    if (!data) { regs[0] = 0x1000000c; return 0; }
                    plist_from_memory(data, length, &options, NULL);
                    if (options && plist_get_node_type(options) != PLIST_DICT) {
                        plist_free(options);
                        options = NULL;
                    }
                }
                uint32_t name = ios_port_acquire(IOS_RENDER_CLIENT);
                if (!name) { plist_free(options); regs[0] = 0x1000000d; return 0; }
                struct ios_port *client = &ios_ports[(name >> 8)-1];
                for (unsigned i = 0; i < 3; i++)
                    client->render_ports[i] = read_le32(msg+28+12*i);
                client->render_options = options;
                client->render_flags = read_le32(msg+88);
                reply[7] = name;
                reply[12] = name >> 8;
                reply[13] = (uint32_t)getpid();
                memcpy(out, reply, sizeof reply);
                regs[0] = 0;
                return 0;
            }
            if (dest && dest == ios_audio_service && id == 54000 && regs[2] == 56 && bits == 0x80131513 &&
                read_le32(msg+24) == 1) {
                /* AudioSessionCreateForPID(client port, pid, flags) -> session ID, attributes */
                static uint32_t last_session;
                uint32_t reply[] = {18u<<8,44,0,port,0,54100,0,1,0,++last_session,0,0,8};
                if (regs[3] < sizeof reply) { regs[0] = 0x10004004; return 0; }
                void *out = arm_exec_a64_image_pointer(regs[0],sizeof reply,2);
                if (!out) { regs[0] = 0x10004008; return 0; }
                memcpy(out,reply,sizeof reply);
                regs[0] = 0;
                return 0;
            }
            if (dest && dest == ios_audio_service && ((id >= 54001 && id <= 54007) || id == 54010) &&
                (bits == 0x131513 || bits == 0x1513 || bits == 0x80131513)) {
                /* AudioSession routines that only return a status: destroy, add/remove listener,
                 * app-will-terminate, set-active, silence, set-property, deactivate. */
                uint32_t reply[] = {18u<<8,36,0,port,0,id+100,0,1,0,0,8};
                if (regs[3] < sizeof reply) { regs[0] = 0x10004004; return 0; }
                void *out = arm_exec_a64_image_pointer(regs[0],sizeof reply,2);
                if (!out) { regs[0] = 0x10004008; return 0; }
                memcpy(out,reply,sizeof reply);
                regs[0] = 0;
                return 0;
            }
            if (trace && dest && dest == ios_audio_service && id == 54008)
                fprintf(stderr, "[ios] AudioSession GetProperty session=%u property=%#x (%.4s)\n",
                        read_le32(msg+32), read_le32(msg+36), (const char *)msg+36);
            if (dest && dest == ios_audio_service && id == 54008 && regs[2] == 40 && bits == 0x131513) {
                /* AudioSessionGetProperty: a complex reply with one empty OOL descriptor, the inline
                 * value and two attribute words. Every property read so far is a UInt32. */
                uint32_t value = 0; /* e.g. AudioInputAvailable: no microphone is wired */
                uint32_t reply[19] = {0x80001200, 68, 0, port, 0, 54108, 1,
                                      0, 0,          /* OOL address */
                                      1u << 24, 0,   /* OOL deallocate, copy, pad, type=1; size */
                                      0, 1,          /* NDR */
                                      4, value,      /* inline data count and data */
                                      0, 0,          /* attribute words */
                                      0, 8};         /* trailer */
                if (regs[3] < sizeof reply) { regs[0] = 0x10004004; return 0; }
                void *out = arm_exec_a64_image_pointer(regs[0],sizeof reply,2);
                if (!out) { regs[0] = 0x10004008; return 0; }
                memcpy(out,reply,sizeof reply);
                regs[0] = 0;
                return 0;
            }
            if (dest && dest == ios_audio_service && id == 54009 && regs[2] == 36 && bits == 0x131513) {
                /* ASClient_AudioSessionGetServerPID returns both a server PID and an OSStatus.
                 * Use the same host process identity as AudioSessionLookUpServerPID. */
                uint32_t reply[] = {18u<<8,44,0,port,0,54109,0,1,0,(uint32_t)getpid(),0,0,8};
                if (regs[3] < sizeof reply) { regs[0] = 0x10004004; return 0; }
                void *out = arm_exec_a64_image_pointer(regs[0],sizeof reply,2);
                if (!out) { regs[0] = 0x10004008; return 0; }
                memcpy(out,reply,sizeof reply);
                regs[0] = 0;
                return 0;
            }
            if (dest && dest == ios_audio_service && id == 54011 && regs[2] == 24) {
                /* AudioSession lookup: the host answers for the audio server, which has its own PID. */
                uint32_t reply[] = {18u<<8,40,0,port,0,54111,0,1,0,(uint32_t)getpid(),0,8};
                if (regs[3] < sizeof reply) { regs[0] = 0x10004004; return 0; }
                void *out = arm_exec_a64_image_pointer(regs[0],sizeof reply,2);
                if (!out) { regs[0] = 0x10004008; return 0; }
                memcpy(out,reply,sizeof reply);
                regs[0] = 0;
                return 0;
            }
            if (dest && dest == ios_render_service && id == 40232 && regs[2] == 24) {
                /* CASGetNeededAlignment uses QuartzCore's four-byte surface
                 * alignment when the framebuffer supplies no override. */
                uint32_t reply[] = {18u << 8, 40, 0, port, 0, 40332, 0, 1, 0, 4, 0, 8};
                if (regs[3] < sizeof reply) { regs[0] = 0x10004004; return 0; }
                void *out = arm_exec_a64_image_pointer(regs[0], sizeof reply, 2);
                if (!out) { regs[0] = 0x10004008; return 0; }
                memcpy(out, reply, sizeof reply);
                regs[0] = 0;
                return 0;
            }
            if (dest && dest == ios_render_service && id == 40228 && regs[2] == 44) {
                /* The compositor advertises one fixed native mode for its LCD. */
                uint32_t code = read_le32(msg+32) != 1 || read_le64(msg+36) != UINT64_MAX ||
                                arm_exec_host_window_close_requested() ? 5 : 0;
                uint32_t reply[] = {18u<<8,36,0,port,0,id+100,0,1,code,0,8};
                if (regs[3] < sizeof reply) { regs[0] = 0x10004004; return 0; }
                void *out = arm_exec_a64_image_pointer(regs[0],sizeof reply,2);
                if (!out) { regs[0] = 0x10004008; return 0; }
                memcpy(out,reply,sizeof reply);
                regs[0] = 0;
                return 0;
            }
            if (dest && dest == ios_render_service && id == 40226 && regs[2] == 36) {
                /* CASGetDisplayInfo has a variable-length inline display name,
                 * an out-of-line mode list, and an optional display-link port. */
                uint32_t reply[49] = {0x80001200, 188, 0, port, 0, 40326, 2,
                                      0, 0, 0x01000100, 8, 0, 0, 17u << 16, 0, 1};
                unsigned bytes = sizeof reply;
                if (read_le32(msg+32) != 1 || arm_exec_host_window_close_requested()) {
                    reply[0] = 18u << 8;
                    reply[1] = 36;
                    reply[6] = 0;
                    reply[7] = 1;
                    reply[8] = 5;
                    bytes = 44;
                }
                if (regs[3] < bytes) { regs[0] = 0x10004004; return 0; }
                void *out = arm_exec_a64_image_pointer(regs[0], bytes, 2);
                if (!out) { regs[0] = 0x10004008; return 0; }
                if (reply[1] == 188) {
                    uint64_t modes = 0, native_mode = UINT64_MAX;
                    if (ios_vm_allocate64(&modes, sizeof native_mode, 0, 1, 3)) break;
                    memcpy((void *)(uintptr_t)modes, &native_mode, sizeof native_mode);
                    memcpy(reply+7, &modes, sizeof modes);
                    reply[19] = 4;
                    memcpy(reply+20, "LCD", 4);
                    reply[21] = sizeof native_mode;
                    memcpy(reply+22, &native_mode, 8); /* current and preferred mode */
                    memcpy(reply+24, &native_mode, 8);
                    struct ios_panel_extent panel = ios_panel_pixels();
                    reply[28] = reply[32] = panel.width;
                    reply[29] = reply[33] = panel.height;
                    double period = 1.0 / 60.0;
                    memcpy(reply+40, &period, 8);
                    memcpy(reply+42, &period, 8);
                }
                reply[bytes/4-2] = 0;
                reply[bytes/4-1] = 8;
                memcpy(out, reply, bytes);
                regs[0] = 0;
                return 0;
            }
            if (dest == ios_render_service && dest && id == 40225 && regs[2] == 24) {
                uint32_t reply[] = {0x80001200, 56, 0, port, 0, 40325, 1,
                                    0, 0, 0x01000100, 0, 0, 1, 0, 0, 8};
                if (regs[3] < sizeof reply) { regs[0] = 0x10004004; return 0; }
                void *out = arm_exec_a64_image_pointer(regs[0], sizeof reply, 2);
                if (!out) { regs[0] = 0x10004008; return 0; }
                uint64_t address = 0;
                char *bytes = NULL;
                uint32_t length = 0;
                ios_render_displays(&bytes, &length);
                if (!bytes || !length || ios_vm_allocate64(&address, length, 0, 1, 3)) {
                    plist_mem_free(bytes);
                    break;
                }
                memcpy((void *)(uintptr_t)address, bytes, length);
                plist_mem_free(bytes);
                memcpy(reply+7, &address, 8);
                reply[10] = reply[13] = length;
                memcpy(out, reply, sizeof reply);
                regs[0] = 0;
                return 0;
            }
            if (id == 3217 && regs[2] == 44 && bits == 0x1513 && ios_port_is(dest, IOS_TASK)) {
                uint32_t name = read_le32(msg+32), flavor = read_le32(msg+36);
                uint32_t count = flavor == 1 ? 1 : flavor == 2 ? 10 : flavor == 7 ? 17 : 0;
                if (!count) break;
                uint32_t reply[29] = {18u<<8, 36, 0, port, 0, id+100, 0, 1};
                if (read_le32(msg+40) < count) reply[8] = 5;
                else if (flavor == 1 && (!name || name == UINT32_MAX)) reply[1] = 40;
                else if (!ios_port_is(name, IOS_RECEIVE) && !ios_port_is(name, IOS_REPLY))
                    reply[8] = ((name & 255) == 3 && (name >> 8) && (name >> 8) <= ios_port_count) ? 17 : 15;
                else {
                    const struct ios_port *p = &ios_ports[(name >> 8)-1];
                    reply[1] = 40+4*count;
                    reply[9] = count;
                    if (flavor == 1) reply[10] = p->queue_limit;
                    else {
                        for (uint32_t i = 0; i < ios_port_count; i++)
                            for (const struct ios_port_member *m = ios_ports[i].members; m; m = m->next)
                                reply[10] += m->name == name;
                        reply[11] = p->sequence;
                        reply[12] = p->make_send_count;
                        reply[13] = p->queue_limit;
                        reply[14] = p->queued;
                        reply[16] = p->send_refs != 0;
                        reply[17] = p->destruction_notify != 0;
                        reply[19] = ((p->options & 1) ? 2u : 0) | ((p->options & 32) ? 4u : 0);
                    }
                }
                reply[reply[1]/4+1] = 8;
                unsigned bytes = reply[1]+8;
                if (regs[3] < bytes) { regs[0] = 0x10004004; return 0; }
                void *out = arm_exec_a64_image_pointer(regs[0], bytes, 2);
                if (!out) { regs[0] = 0x10004008; return 0; }
                memcpy(out, reply, bytes);
                regs[0] = 0;
                return 0;
            }
            if (id == 3201 && regs[2] == 36 && bits == 0x1513 && ios_port_is(dest, IOS_TASK)) {
                uint32_t reply[12];
                unsigned bytes = ios_port_type_reply(read_le32(msg+32), port, reply)+8;
                if (regs[3] < bytes) { regs[0] = 0x10004004; return 0; }
                void *out = arm_exec_a64_image_pointer(regs[0], bytes, 2);
                if (!out) { regs[0] = 0x10004008; return 0; }
                memcpy(out, reply, bytes);
                regs[0] = 0;
                return 0;
            }
            if (id == 3405 && regs[2] == 40 && bits == 0x1513 && ios_port_is(dest,IOS_TASK) &&
                read_le32(msg+32) == 15) { /* TASK_AUDIT_TOKEN */
                uint32_t count = read_le32(msg+36), size = count < 8 ? 36 : 72;
                uint32_t reply[20] = {18u<<8,size,0,port,0,id+100,0,1,count < 8 ? 4 : 0,8};
                if (count >= 8) ios_audit_token(reply+10,(uint32_t)getpid(),ios_uid,ios_gid);
                reply[size/4] = 0;
                reply[size/4+1] = 8;
                if (regs[3] < size+8) { regs[0] = 0x10004004; return 0; }
                void *out = arm_exec_a64_image_pointer(regs[0],size+8,2);
                if (!out) { regs[0] = 0x10004008; return 0; }
                memcpy(out,reply,size+8);
                regs[0] = 0;
                return 0;
            }
            if (id == 4807 && regs[2] == 56 && bits == 0x1513 && ios_port_is(dest, IOS_TASK)) {
                /* mach_vm_copy(task, source, size, destination) within the guest address space. */
                uint64_t from = read_le64(msg+32), size = read_le64(msg+40), to = read_le64(msg+48);
                uint32_t reply[] = {18u<<8,36,0,port,0,id+100,0,1,0,0,8};
                const void *src = size ? arm_exec_a64_image_pointer(from,size,1) : NULL;
                void *dst = size ? arm_exec_a64_image_pointer(to,size,2) : NULL;
                if ((from | to | size) & 16383) reply[8] = 4;          /* KERN_INVALID_ARGUMENT */
                else if (!src || !dst) reply[8] = 1;                   /* KERN_INVALID_ADDRESS */
                else memmove(dst, src, size);
                if (regs[3] < sizeof reply) { regs[0] = 0x10004004; return 0; }
                void *out = arm_exec_a64_image_pointer(regs[0],sizeof reply,2);
                if (!out) { regs[0] = 0x10004008; return 0; }
                memcpy(out,reply,sizeof reply);
                regs[0] = 0;
                return 0;
            }
            if (id == 11601 && regs[2] == 40 && bits == 0x1513 && ios_service_destination(dest) &&
                (regs[1] & 3) == 3) {
                /* libsystem_trace's synchronous request on its log stream: logd is not run, so the
                 * stream accepts it (KERN_SUCCESS). */
                uint32_t reply[] = {18u<<8,36,0,port,0,id+100,0,1,0};
                if (regs[3] < sizeof reply) { regs[0] = 0x10004004; return 0; }
                void *out = arm_exec_a64_image_pointer(regs[0],sizeof reply,2);
                if (!out) { regs[0] = 0x10004008; return 0; }
                memcpy(out,reply,sizeof reply);
                regs[0] = 0;
                return 0;
            }
            if (id == 4808 && regs[2] == 56 && bits == 0x1513 && ios_port_is(dest, IOS_TASK)) {
                /* mach_vm_read_overwrite(task, address, size, data) -> outsize, within the guest address space. */
                uint64_t from = read_le64(msg+32), size = read_le64(msg+40), to = read_le64(msg+48);
                uint32_t reply[] = {18u<<8,44,0,port,0,id+100,0,1,0,0,0};
                const void *src = size ? arm_exec_a64_image_pointer(from,size,1) : NULL;
                void *dst = size ? arm_exec_a64_image_pointer(to,size,2) : NULL;
                if (size && (!src || !dst)) reply[8] = 1;              /* KERN_INVALID_ADDRESS */
                else {
                    if (size) memmove(dst, src, size);
                    reply[9] = (uint32_t)size; reply[10] = (uint32_t)(size >> 32);
                }
                if (regs[3] < sizeof reply) { regs[0] = 0x10004004; return 0; }
                void *out = arm_exec_a64_image_pointer(regs[0],sizeof reply,2);
                if (!out) { regs[0] = 0x10004008; return 0; }
                memcpy(out,reply,sizeof reply);
                regs[0] = 0;
                return 0;
            }
            if (id == 3612 && regs[2] == 40 && bits == 0x1513 && ios_port_is(dest, IOS_THREAD)) {
                /* thread_info: THREAD_BASIC_INFO (3) and THREAD_SCHED_TIMESHARE_INFO (10). */
                uint32_t flavor = read_le32(msg+32), capacity = read_le32(msg+36);
                const struct ios_port *t = &ios_ports[(dest>>8)-1];
                uint32_t info[10] = {0}, count = 0, code = 0;
                if (flavor == 3) {
                    count = 10;
                    info[4] = 0;                 /* cpu_usage */
                    info[5] = 1;                 /* POLICY_TIMESHARE */
                    info[6] = 3;                 /* TH_STATE_WAITING */
                    info[7] = 0;                 /* flags */
                } else if (flavor == 10) {
                    count = 5;
                    uint32_t base = t->base_priority ? t->base_priority : 31;
                    info[0] = 63; info[1] = base; info[2] = base; /* max, base, current priority */
                } else code = 4;
                if (!code && capacity < count) code = 5; /* KERN_NO_SPACE */
                uint32_t size = code ? 36 : 40+4*count;
                uint32_t reply[12 + sizeof info / sizeof info[0]] = {18u<<8,size,0,port,0,id+100,0,1,code,count};
                memcpy(reply+10, info, 4*count);
                reply[size/4] = 0;
                reply[size/4+1] = 8;
                if (regs[3] < size+8) { regs[0] = 0x10004004; return 0; }
                void *out = arm_exec_a64_image_pointer(regs[0],size+8,2);
                if (!out) { regs[0] = 0x10004008; return 0; }
                memcpy(out,reply,size+8);
                regs[0] = 0;
                return 0;
            }
            if (id == 3616 && regs[2] >= 44 && bits == 0x1513 && ios_port_is(dest, IOS_THREAD)) {
                uint32_t policy = read_le32(msg+32), count = read_le32(msg+36);
                if (count > 5 || regs[2] != 44u+count*4) break;
                struct ios_port *t = &ios_ports[(dest>>8)-1];
                uint32_t reply[] = {18u<<8,36,0,port,0,id+100,0,1,0,0,8};
                if (regs[3] < sizeof reply) { regs[0] = 0x10004004; return 0; }
                void *out = arm_exec_a64_image_pointer(regs[0],sizeof reply,2);
                if (!out) { regs[0] = 0x10004008; return 0; }
                if (policy != 1 && policy != 2 && policy != 4) reply[8] = 28;
                else if (count != (policy == 2 ? 2u : 1u)) reply[8] = 4;
                else {
                    uint32_t priority = read_le32(msg+40);
                    if ((int32_t)priority > 63 && !read_le32(msg+40+count*4)) reply[8] = 27;
                    else if (priority > 127) reply[8] = 4;
                    else if (!t->thread_id) reply[8] = 37;
                    else {
                        t->base_priority = priority > 63 ? 63 : priority;
                        t->schedule_policy = policy;
                    }
                }
                memcpy(out, reply, sizeof reply);
                regs[0] = 0;
                return 0;
            }
            if ((id == 3605 || id == 3606) && regs[2] == 24 && bits == 0x1513 &&
                ios_port_is(dest, IOS_THREAD)) {
                uint32_t reply[] = {18u<<8,36,0,port,0,id+100,0,1,0,0,8};
                if (regs[3] < sizeof reply) { regs[0] = 0x10004004; return 0; }
                void *out = arm_exec_a64_image_pointer(regs[0],sizeof reply,2);
                if (!out) { regs[0] = 0x10004008; return 0; }
                reply[8] = arm_exec_a64_image_suspend(ios_ports[(dest >> 8)-1].thread_id, id == 3606);
                memcpy(out,reply,sizeof reply);
                regs[0] = 0;
                return 0;
            }
            if (id == 3603 && regs[2] == 40 && bits == 0x1513 && ios_port_is(dest, IOS_THREAD) &&
                read_le32(msg+32) == 6) { /* ARM_THREAD_STATE64 */
                uint64_t state[34] = {0};
                uint32_t cpsr = 0, tid = ios_ports[(dest >> 8)-1].thread_id;
                uint32_t code = read_le32(msg+36) < 68 ? 4 :
                    arm_exec_a64_image_registers(tid,state,state+31,state+32,&cpsr) ? 37 : 0;
                state[33] = cpsr;
                uint32_t size = code ? 36 : 40+sizeof state;
                uint32_t hdr[] = {18u<<8,size,0,port,0,id+100,0,1,code,68};
                if (regs[3] < size+8) { regs[0] = 0x10004004; return 0; }
                msg = arm_exec_a64_image_pointer(regs[0],size+8,2);
                if (!msg) { regs[0] = 0x10004008; return 0; }
                memcpy(msg,hdr,code ? 36 : 40);
                if (!code) memcpy(msg+40,state,sizeof state);
                const uint32_t trailer[] = {0,8};
                memcpy(msg+size,trailer,sizeof trailer);
                regs[0] = 0;
                return 0;
            }
            if (id == 3402 && regs[2] == 24 && bits == 0x1513 && ios_port_is(dest, IOS_TASK)) {
                uint32_t count = 0;
                if (!ios_current_thread_port(arm_exec_a64_image_tid(), 0)) break;
                for (uint32_t i = 0; i < ios_port_count; i++)
                    if (ios_ports[i].kind == IOS_THREAD && ios_ports[i].thread_id) count++;
                uint64_t list = 0;
                uint32_t code = ios_vm_allocate64(&list, (uint64_t)count*4, 0, 1, 3);
                uint32_t reply[] = {0x80001200,56,0,port,0,id+100,1,list,list>>32,
                                    0x02110100,count,0,1,count,0,8};
                if (code) {
                    reply[0] = 18u<<8;
                    reply[1] = 36;
                    reply[6] = 0; reply[7] = 1; reply[8] = code;
                    reply[9] = 0; reply[10] = 8;
                }
                uint32_t bytes = reply[1]+8;
                void *out = regs[3] >= bytes ? arm_exec_a64_image_pointer(regs[0],bytes,2) : NULL;
                if (!out) {
                    if (list) ios_vm_unmap64(list, ((uint64_t)count*4+16383) & ~UINT64_C(16383));
                    regs[0] = regs[3] < bytes ? 0x10004004 : 0x10004008;
                    return 0;
                }
                if (!code) {
                    uint32_t *names = arm_exec_a64_image_pointer(list,(size_t)count*4,2);
                    for (uint32_t i = 0; i < ios_port_count; i++) {
                        struct ios_port *t = &ios_ports[i];
                        if (t->kind != IOS_THREAD || !t->thread_id) continue;
                        if (t->send_refs < 65535) t->send_refs++;
                        *names++ = ((i+1) << 8) | 3;
                    }
                }
                memcpy(out,reply,bytes);
                regs[0] = 0;
                return 0;
            }
            if (id == 4813 && regs[2] == 92 && ios_port_is(dest, IOS_TASK) &&
                bits == 0x80001513 && read_le32(msg+24) == 1 &&
                read_le32(msg+36) == (19u << 16) && read_le32(msg+84)) {
                uint64_t address = read_le64(msg+48);
                uint32_t cur = 0, max = 0;
                uint32_t code = !ios_port_is(read_le32(msg+28),IOS_TASK) ||
                    read_le32(msg+88) > 2 ? 4 :
                    ios_vm_copy_remap64(&address, read_le64(msg+56), read_le64(msg+64),
                                        read_le32(msg+72), read_le64(msg+76), &cur, &max);
                uint32_t size = code ? 36 : 52;
                uint32_t reply[] = {18u<<8,size,0,port,0,id+100,0,1,code,
                                    address,address>>32,cur,max,0,8};
                reply[size/4] = 0;
                reply[size/4+1] = 8;
                if (regs[3] < size+8) { regs[0] = 0x10004004; return 0; }
                msg = arm_exec_a64_image_pointer(regs[0], size+8, 2);
                if (!msg) { regs[0] = 0x10004008; return 0; }
                memcpy(msg, reply, size+8);
                regs[0] = 0;
                return 0;
            }
            if (id == 4817 && regs[2] == 68 && ios_port_is(read_le32(msg+8), IOS_TASK) &&
                read_le32(msg) == 0x80001513 && read_le32(msg+24) == 1 &&
                read_le32(msg+36) == (19u << 16) && !read_le32(msg+28)) {
                uint64_t addr = read_le64(msg+56), size = read_le64(msg+48);
                uint64_t base = addr & ~UINT64_C(16383);
                uint32_t permission = read_le32(msg+64), code = 0, name = 0;
                int copy = !!(permission & 0x200000); /* MAP_MEM_VM_COPY */
                if (permission & ~0x00600047u) break;
                unsigned prot = permission & 7;
                if (!size || addr > UINT64_MAX-size || addr+size > UINT64_MAX-16383) code = 1;
                else {
                    size = ((addr+size+16383) & ~UINT64_C(16383)) - base;
                    if (!arm_exec_a64_image_pointer(base,size,0)) code = 1;
                    else if (permission & 0x40) { /* VM_PROT_IS_MASK */
                        for (unsigned bit = 1; bit <= 4; bit <<= 1)
                            if ((prot & bit) && !arm_exec_a64_image_pointer(base,size,bit)) prot &= ~bit;
                        if (!prot) code = 2;
                    } else if (!arm_exec_a64_image_pointer(base,size,prot)) code = 2;
                }
                unsigned bytes = code ? 44 : 64;
                if (regs[3] < bytes) { regs[0] = 0x10004004; return 0; }
                msg = arm_exec_a64_image_pointer(regs[0], bytes, 2);
                if (!msg) { regs[0] = 0x10004008; return 0; }
                int fd = -1;
                if (!code && copy) {
                    /* A copied entry keeps the bytes from creation time, independently
                     * of later writes and deallocations in the exporting task. */
                    const void *src = arm_exec_a64_image_pointer(base,size,1);
                    if (!src) code = 2;
                    else {
                        fd = memfd_create("MachMemoryCopy",MFD_CLOEXEC);
                        if (fd < 0 || pwrite(fd,src,size,0) != (ssize_t)size) code = 6;
                    }
                }
                if (!code && !(name = ios_port_acquire(IOS_MEMORY_ENTRY))) code = 6;
                if (code && fd >= 0) close(fd);
                if (code) {
                    uint32_t reply[] = {18u<<8,36,0,port,0,id+100,0,1,code,0,8};
                    memcpy(msg, reply, sizeof reply);
                } else {
                    struct ios_port *entry = &ios_ports[(name >> 8)-1];
                    entry->memory_base = copy ? 0 : base;
                    entry->backing_fd_plus_one = fd+1;
                    entry->memory_size = size;
                    entry->memory_protection = prot;
                    uint32_t reply[] = {0x80001200,56,0,port,0,id+100,1,name,0,17u<<16,
                                        0,1,size,size>>32,0,8};
                    memcpy(msg, reply, sizeof reply);
                }
                regs[0] = 0;
                return 0;
            }
            if (id == 4811 && regs[2] == 100 && ios_port_is(read_le32(msg+8), IOS_TASK) &&
                read_le32(msg) == 0x80001513 && read_le32(msg+24) == 1 &&
                read_le32(msg+36) == (19u << 16)) {
                uint64_t addr = read_le64(msg+48);
                uint32_t prot = read_le32(msg+88), max = read_le32(msg+92);
                uint32_t object = read_le32(msg+28);
                uint32_t code = ((prot & ~max) || (max & ~7u) || read_le32(msg+96) > 2)
                              ? 4 : 0;
                if (!code && !object) code = ios_vm_allocate64(&addr, read_le64(msg+56), read_le64(msg+64),
                                                      read_le32(msg+72), prot);
                if (!code && object) {
                    if (!ios_port_is(object, IOS_MEMORY_ENTRY)) code = 4;
                    else {
                        struct ios_port *entry = &ios_ports[(object>>8)-1];
                        uint64_t length = read_le64(msg+56), offset = read_le64(msg+76);
                        uint32_t flags = read_le32(msg+72);
                        if (ios_memory_entry_fd(entry) < 0) break;
                        if ((offset & 16383) || offset >= entry->memory_size ||
                            length > entry->memory_size-offset) code = 4;
                        else if (max & ~entry->memory_protection) code = 2;
                        else {
                            if (!length) length = entry->memory_size-offset;
                            length = (length+16383) & ~UINT64_C(16383);
                            code = ios_vm_allocate64(&addr,length,read_le64(msg+64),flags,0);
                            if (!code && !arm_exec_a64_image_mmap(addr,length,prot,
                                    !read_le32(msg+84),1,entry->backing_fd_plus_one-1,offset)) {
                                ios_vm_unmap64(addr,length);
                                code = 3;
                            }
                        }
                    }
                }
                unsigned size = code ? 36 : 44;
                uint32_t reply[] = {18u<<8, size, 0, port, 0, id+100, 0, 1, code,
                                    addr, addr >> 32, 0, 8};
                reply[size/4] = 0;
                reply[size/4+1] = 8;
                if (regs[3] < size+8) { regs[0] = 0x10004004; return 0; }
                msg = arm_exec_a64_image_pointer(regs[0], size+8, 2);
                if (!msg) { regs[0] = 0x10004008; return 0; }
                memcpy(msg, reply, size+8);
                regs[0] = 0;
                return 0;
            }
            if (id == 1000 && bits == 0x1513 && regs[2] == 24 &&
                (ios_port_is(dest, IOS_SYSTEM_CLOCK) || ios_port_is(dest, IOS_CALENDAR_CLOCK))) {
                uint64_t ns = ios_clock_ns(ios_port_is(dest, IOS_SYSTEM_CLOCK) ?
                                           CLOCK_MONOTONIC : CLOCK_REALTIME);
                uint32_t reply[] = {18u << 8, 44, 0, port, 0, id+100, 0, 1, 0,
                                    ns / 1000000000, ns % 1000000000, 0, 8};
                if (regs[3] < sizeof reply) { regs[0] = 0x10004004; return 0; }
                msg = arm_exec_a64_image_pointer(regs[0], sizeof reply, 2);
                if (!msg) { regs[0] = 0x10004008; return 0; }
                memcpy(msg, reply, sizeof reply);
                regs[0] = 0;
                return 0;
            }
            if (id == 200 && regs[2] == 40 && read_le32(msg) == 0x1513 &&
                ios_port_is(read_le32(msg+8), IOS_HOST) && read_le32(msg+32) == 5) {
                uint32_t reply[20];
                size_t n = ios_priority_reply(reply, port, read_le32(msg+36));
                if (regs[3] < n) { regs[0] = 0x10004004; return 0; }
                msg = arm_exec_a64_image_pointer(regs[0], n, 2);
                if (!msg) { regs[0] = 0x10004008; return 0; }
                memcpy(msg, reply, n);
                regs[0] = 0;
                return 0;
            }
            if (id == 200 && regs[2] == 40 && read_le32(msg) == 0x1513 &&
                ios_port_is(read_le32(msg+8), IOS_HOST) && read_le32(msg+32) == 1) {
                /* HOST_BASIC_INFO: the A7's two cores and one gigabyte of memory. */
                uint32_t info[12] = {2, 2, 1u<<30, 0x0100000c, 1, 0, 2, 2, 2, 2, 1u<<30, 0};
                uint32_t count = read_le32(msg+36);
                uint32_t code = count < 12 ? 5 : 0; /* KERN_NO_SPACE */
                uint32_t size = code ? 36 : 40 + sizeof info;
                uint32_t reply[24] = {18u<<8, size, 0, port, 0, id+100, 0, 1, code, 12};
                if (!code) memcpy(reply+10, info, sizeof info);
                reply[size/4] = 0; reply[size/4+1] = 8;
                if (regs[3] < size+8) { regs[0] = 0x10004004; return 0; }
                void *out = arm_exec_a64_image_pointer(regs[0], size+8, 2);
                if (!out) { regs[0] = 0x10004008; return 0; }
                memcpy(out, reply, size+8);
                regs[0] = 0;
                return 0;
            }
            uint32_t code = 0;
            if (id == 217 && regs[2] == 52 && ios_port_is(dest, IOS_HOST) &&
                bits == 0x80001513 && read_le32(msg+24) == 1 && read_le32(msg+36) == (21u << 16)) {
                uint32_t name = read_le32(msg+28), type = read_le32(msg+48);
                if (!ios_port_is(name, IOS_RECEIVE) && !ios_port_is(name, IOS_REPLY)) code = 20;
                else if (type > 1) code = 4;
                else {
                    struct ios_port *notify = &ios_ports[(name >> 8)-1];
                    if (notify->timer || notify->calendar_notification) code = 5;
                    else notify->calendar_notification = type+1;
                }
            } else if (id == 412 && regs[2] == 40 && read_le32(msg) == 0x1513 &&
                ios_port_is(read_le32(msg+8), IOS_HOST)) {
                code = 4; /* Ordinary host port cannot supply host_priv_t. */
            } else if (!ios_port_is(read_le32(msg+8), IOS_TASK)) break;
            else if (id == 3213 && regs[2] == 60 && bits == 0x80001513 && read_le32(msg+24) == 1 &&
                     read_le32(msg+52) == 72 && read_le32(msg+36) == (21u << 16)) {
                /* Request a dead-name notification for a send right. */
                uint32_t name = read_le32(msg+48), notify = read_le32(msg+28), index = name >> 8;
                if ((name & 255) != 3 || !index || index > ios_port_count ||
                    ios_ports[index-1].kind == IOS_PORT_UNUSED) code = 15;
                else if (!ios_ports[index-1].send_refs && ios_ports[index-1].kind != IOS_DEAD_NAME) code = 17;
                else if (!ios_port_is(notify, IOS_RECEIVE) && !ios_port_is(notify, IOS_REPLY)) code = 20;
                else {
                    struct ios_port *target = &ios_ports[index-1];
                    uint32_t reply[] = {0x80001200,40,0,port,0,id+100,1,target->dead_name_notify,0,18u<<16,0,8};
                    if (regs[3] < sizeof reply) { regs[0] = 0x10004004; return 0; }
                    void *out = arm_exec_a64_image_pointer(regs[0], sizeof reply, 2);
                    if (!out) { regs[0] = 0x10004008; return 0; }
                    target->dead_name_notify = notify;
                    if (target->kind == IOS_DEAD_NAME) ios_notify_dead_name(name);
                    memcpy(out, reply, sizeof reply);
                    regs[0] = 0;
                    return 0;
                }
            }
            else if (id == 3213 && regs[2] == 60 && bits == 0x80001513 &&
                     read_le32(msg+24) == 1 && (read_le32(msg+52) == 69 || read_le32(msg+52) == 66 || read_le32(msg+52) == 70) &&
                     read_le32(msg+36) == (21u << 16)) {
                uint32_t name = read_le32(msg+48), notify = read_le32(msg+28);
                int possible = read_le32(msg+52) == 66;
                int no_senders = read_le32(msg+52) == 70;
                if (!possible && !no_senders && read_le32(msg+56)) code = 4;
                else if (!ios_port_is(name, IOS_RECEIVE) && !ios_port_is(name, IOS_REPLY) &&
                         !(possible && ios_service_destination(name))) code = 17;
                else if (notify && !ios_port_is(notify, IOS_RECEIVE) && !ios_port_is(notify, IOS_REPLY)) code = 20;
                else {
                    struct ios_port *target = &ios_ports[(name >> 8)-1];
                    uint32_t sync = read_le32(msg+56);
                    int immediate = sync != 0;
                    uint32_t *previous = no_senders ? &target->no_senders_notify : possible ? &target->send_possible_notify : &target->destruction_notify;
                    uint32_t reply[] = {0x80001200,40,0,port,0,id+100,1,*previous,0,18u<<16,0,8};
                    if (regs[3] < sizeof reply) { regs[0] = 0x10004004; return 0; }
                    msg = arm_exec_a64_image_pointer(regs[0], sizeof reply, 2);
                    if (!msg) { regs[0] = 0x10004008; return 0; }
                    *previous = notify;
                    if (no_senders && sync <= target->make_send_count && ios_last_sender(target)) break;
                    if (possible) {
                        target->send_possible_armed = immediate;
                        if (ios_send_possible(name)) break;
                    }
                    memcpy(msg, reply, sizeof reply);
                    regs[0] = 0;
                    return 0;
                }
            }
            else if ((id == 3413 || id == 3414 || id == 3415) && ios_port_is(dest, IOS_TASK) &&
                     (id == 3414 ? bits == 0x1513 && regs[2] == 36 :
                      bits == 0x80001513 && regs[2] == 60 && read_le32(msg+24) == 1 &&
                      read_le32(msg+36) == (19u << 16))) {
                uint32_t mask = read_le32(msg+(id == 3414 ? 32 : 48));
                struct ios_exception_action next = {0};
                if (id != 3414) next = (struct ios_exception_action){
                    read_le32(msg+28), read_le32(msg+52), read_le32(msg+56)};
                uint32_t behavior = next.behavior & 0x7fffffff;
                if ((mask & ~0x3ffeu) || (next.port && (behavior < 1 || behavior > 3))) code = 4;
                else if (next.port && !ios_port_is(next.port, IOS_RECEIVE)) code = 17;
                else {
                    if (id != 3413) {
                        uint32_t reply[106+3*14+2] = {0};
                        unsigned bytes = ios_exception_reply(reply,port,id,mask);
                        reply[bytes/4+1] = 8;
                        if (regs[3] < bytes+8) { regs[0] = 0x10004004; return 0; }
                        void *out = arm_exec_a64_image_pointer(regs[0],bytes+8,2);
                        if (!out) { regs[0] = 0x10004008; return 0; }
                        memcpy(out,reply,bytes+8);
                        for (unsigned j = 0; j < reply[105]; j++)
                            if (reply[7+3*j]) ios_ports[(reply[7+3*j]>>8)-1].send_refs++;
                    }
                    if (id != 3414) for (unsigned i = 1; i < 14; i++) {
                        if (!(mask & (1u << i))) continue;
                        uint32_t old = ios_task_actions[i].port;
                        if (next.port) ios_ports[(next.port>>8)-1].send_refs++;
                        if (old) ios_ports[(old>>8)-1].send_refs--;
                        ios_task_actions[i] = next;
                    }
                    if (id != 3413) { regs[0] = 0; return 0; }
                }
            }
            else if (id == 3419 && regs[2] == 40 && bits == 0x80001513 &&
                     read_le32(msg+24) == 1 && read_le32(msg+36) == (17u << 16)) {
                code = ios_semaphore_destroy(read_le32(msg+28));
            }
            else if (id == 3218 && regs[2] >= 44 && read_le32(msg) == 0x1513 &&
                     read_le32(msg+36) == 1 && (uint64_t)read_le32(msg+40)*4 == regs[2]-44) {
                code = ios_port_set_limit(read_le32(msg+32), read_le32(msg+40),
                                          regs[2] >= 48 ? read_le32(msg+44) : 0);
            } else if (id == 3410 && regs[2] == 52 && read_le32(msg) == 0x80001513 &&
                     read_le32(msg+24) == 1 && read_le32(msg+36) == (19u << 16) &&
                     read_le32(msg+48) == 10) {
                uint32_t name = read_le32(msg+28);
                if (name && !ios_port_is(name, IOS_RECEIVE)) code = 17;
                else ios_debug_control_port = name;
            } else if ((id == 3444 || id == 3445) && regs[2] == 56 && read_le32(msg) == 0x80001513 &&
                read_le32(msg+24) == 1 && read_le32(msg+36) == 0x01000100) {
                /* task_register_dyld_image_infos / task_unregister_dyld_image_infos */
                uint32_t n = read_le32(msg+40);
                if ((uint64_t)read_le32(msg+52)*40 != n) code = 4;
                else if (n && !arm_exec_a64_image_pointer(read_le64(msg+28), n, 1)) code = 1;
            } else if (!(id == 3447 && regs[2] == 80 && read_le32(msg) == 0x1513)) break;
            uint32_t reply[] = {18u<<8, 36, 0, port, 0, id+100, 0, 1, code, 0, 8};
            if (regs[3] < sizeof reply) { regs[0] = 0x10004004; return 0; }
            msg = arm_exec_a64_image_pointer(regs[0], sizeof reply, 2);
            if (!msg) { regs[0] = 0x10004008; return 0; }
            memcpy(msg, reply, sizeof reply);
            regs[0] = 0;
            return 0;
        }
        case INT32_MIN: /* ARM platform syscall, x3 selects the operation */
            if (regs[3] != 2) break;
            *thread_pointer = regs[0] & ~UINT64_C(7);
            regs[0] = 0;
            return 0;
        case -89: { /* mach_absolute_time above is measured in nanoseconds */
            const uint32_t scale[2] = {1, 1};
            void *out = arm_exec_a64_image_pointer(regs[0], sizeof scale, 2);
            if (out) memcpy(out, scale, sizeof scale);
            regs[0] = out ? 0 : 1;
            return 0;
        }
        case -3: {
            struct timespec now;
            if (clock_gettime(CLOCK_MONOTONIC, &now)) return -1;
            regs[0] = (uint64_t)now.tv_sec * 1000000000 + now.tv_nsec;
            return 0;
        }
        case 58: case 220: {
            char path[1024];
            int error = ios_path64(regs[0], path);
            if (error) return ios_bsd_result64(regs, flags, error);
            if (regs[16] == 58) {
                int fd = ios_open_path64(path, O_PATH | O_NOFOLLOW);
                if (fd < 0) return ios_bsd_result64(regs, flags, -errno);
                char target[1024];
                size_t cap = regs[2] < sizeof target ? regs[2] : sizeof target;
                ssize_t n = readlinkat(fd, "", target, cap);
                if (n < 0) n = -errno;
                close(fd);
                if (n > 0) {
                    void *out = arm_exec_a64_image_pointer(regs[1], n, 2);
                    if (!out) n = -14;
                    else memcpy(out, target, n);
                }
                return ios_bsd_result64(regs, flags, n);
            }
            const uint8_t *list = arm_exec_a64_image_pointer(regs[1], 24, 1);
            if (!list) return ios_bsd_result64(regs, flags, -14);
            uint32_t attrs = read_le32(list+4);
            if (read_le32(list) != 5 || (attrs & ~0x2bu) || (regs[4] & ~1ull) ||
                read_le64(list+8) || read_le64(list+16)) return ios_bsd_result64(regs, flags, -22);
            int fd = ios_open_path64(path, O_PATH | ((regs[4] & 1) ? O_NOFOLLOW : 0));
            if (fd < 0) return ios_bsd_result64(regs, flags, -errno);
            struct stat st;
            error = fstat(fd, &st) < 0 ? -errno : 0;
            close(fd);
            if (error) return ios_bsd_result64(regs, flags, error);
            uint32_t words[263] = {0};
            unsigned n = ios_pack_attrs(path, &st, attrs, words, regs[3]);
            if (n) {
                void *out = arm_exec_a64_image_pointer(regs[2], n, 2);
                if (!out) return ios_bsd_result64(regs, flags, -14);
                memcpy(out, words, n);
            }
            return ios_bsd_result64(regs, flags, 0);
        }
        case 344: return ios_bsd_result64(regs, flags, ios_getdirentries64(regs));
        case 461: return ios_bsd_result64(regs, flags, ios_getattrlistbulk64(regs));
        case 234: case 235: case 236: case 237: case 238: case 239: case 240: case 241: {
            /* Extended attributes: getxattr, fgetxattr, setxattr, fsetxattr, removexattr, fremovexattr,
             * listxattr, flistxattr. Names live in the host's user. namespace; a missing one is ENOATTR. */
            int by_fd = regs[16] & 1; /* odd numbers take a descriptor */
            int op = (regs[16]-234) / 2; /* 0 get, 1 set, 2 remove, 3 list */
            char path[1024], proc[64], name[256] = "user.";
            int target = -1, error = 0;
            if (by_fd) {
                uint32_t slot = regs[0];
                if (slot >= ios_nofile_default || !ios_fds[slot]) return ios_bsd_result64(regs, flags, -9);
                snprintf(proc, sizeof proc, "/proc/self/fd/%d", ios_fds[slot]-1);
            } else {
                if ((error = ios_path64(regs[0], path))) return ios_bsd_result64(regs, flags, error);
                target = ios_open_path64(path, O_PATH | O_CLOEXEC);
                if (target < 0) return ios_bsd_result64(regs, flags, -errno);
                snprintf(proc, sizeof proc, "/proc/self/fd/%d", target);
            }
            int64_t result;
            if (op == 3) {
                size_t size = regs[1] ? regs[2] : 0;
                char *out = size ? arm_exec_a64_image_pointer(regs[1], size, 2) : NULL;
                if (size && !out) {
                    if (target >= 0) close(target);
                    return ios_bsd_result64(regs, flags, -14);
                }
                char *host = malloc(65536);
                ssize_t n = host ? listxattr(proc, host, 65536) : -1;
                result = n < 0 ? -errno : 0;
                if (n >= 0) { /* strip the namespace prefix from user.* names */
                    size_t used = 0;
                    for (ssize_t i = 0; i < n; i += strlen(host+i)+1)
                        if (!strncmp(host+i, "user.", 5)) {
                            size_t len = strlen(host+i+5)+1;
                            if (out && used+len <= size) memcpy(out+used, host+i+5, len);
                            used += len;
                        }
                    result = used;
                    if (out && used > size) result = -34;
                }
                free(host);
            } else {
                result = ios_string64(regs[1], name+5, sizeof name-5);
                if (!result) {
                    if (op == 2) result = removexattr(proc, name) ? -errno : 0;
                    else {
                        size_t size = regs[3];
                        void *value = regs[2] && size ? arm_exec_a64_image_pointer(regs[2], size, op == 0 ? 2 : 1) : NULL;
                        if (regs[2] && size && !value) result = -14;
                        else if (op == 0) { ssize_t n = getxattr(proc, name, value, value ? size : 0); result = n < 0 ? -errno : n; }
                        else if (size && !value) result = -14;
                        else {
                            int options = (regs[5] & 2 ? XATTR_CREATE : 0) |
                                          (regs[5] & 4 ? XATTR_REPLACE : 0);
                            result = setxattr(proc, name, value ? value : "", size, options) ? -errno : 0;
                        }
                    }
                }
            }
            if (target >= 0) close(target);
            if (result == -ENODATA) result = -93; /* ENOATTR */
            return ios_bsd_result64(regs, flags, result);
        }
        case 347: { /* getfsstat64: the read-only system volume and the writable data volume */
            static const struct { const char *on, *from; } volumes[] = {{"/", "/dev/disk0s1s1"}, {"/private/var", "/dev/disk0s1s2"}};
            const size_t record = 2168;
            if (!regs[0]) return ios_bsd_result64(regs, flags, 2);
            unsigned fit = regs[1] / record < 2 ? (unsigned)(regs[1] / record) : 2;
            for (unsigned i = 0; i < fit; i++) {
                uint8_t *st = arm_exec_a64_image_pointer(regs[0] + i*record, record, 2);
                if (!st) return ios_bsd_result64(regs, flags, -14);
                memset(st, 0, record);
                uint32_t bsize = 4096, iosize = 4096, owner = 0, type = 17, mflags = i ? 0x14000000u : 0x1000001u;
                uint64_t blocks = 3u << 20, avail = 1u << 20, files = 1u << 20;
                memcpy(st, &bsize, 4); memcpy(st+4, &iosize, 4);
                memcpy(st+8, &blocks, 8); memcpy(st+16, &avail, 8); memcpy(st+24, &avail, 8);
                memcpy(st+32, &files, 8); memcpy(st+40, &files, 8);
                memcpy(st+56, &owner, 4); memcpy(st+60, &type, 4); memcpy(st+64, &mflags, 4);
                snprintf((char *)st+72, 16, "hfs");
                snprintf((char *)st+88, 1024, "%s", volumes[i].on);
                snprintf((char *)st+1112, 1024, "%s", volumes[i].from);
            }
            return ios_bsd_result64(regs, flags, fit);
        }
        case 345: case 346: { /* statfs64, fstatfs64 */
            int fd, data, error;
            if (regs[16] == 346) {
                uint32_t slot = regs[0];
                if (slot >= ios_nofile_default || !ios_fds[slot]) return ios_bsd_result64(regs, flags, -9);
                fd = ios_fds[slot]-1;
                data = ios_fd_data_volume[slot];
            } else {
                char path[1024];
                error = ios_path64(regs[0], path);
                if (error) return ios_bsd_result64(regs, flags, error);
                fd = ios_open_path64(path, O_PATH);
                if (fd < 0) return ios_bsd_result64(regs, flags, -errno);
                data = ios_data_volume(path);
            }
            struct statvfs v;
            struct stat st;
            error = (fstatvfs(fd, &v) || fstat(fd, &st)) ? -errno : 0;
            if (regs[16] == 345) close(fd);
            if (error) return ios_bsd_result64(regs, flags, error);
            struct {
                uint32_t bsize, iosize;
                uint64_t blocks, bfree, bavail, files, ffree;
                uint32_t fsid[2], owner, type, flags, subtype;
                char format[16], mount[1024], device[1024];
                uint32_t reserved[8];
            } reply = {0};
            reply.bsize = v.f_frsize;
            reply.iosize = v.f_bsize;
            reply.blocks = v.f_blocks; reply.bfree = v.f_bfree; reply.bavail = v.f_bavail;
            reply.files = v.f_files; reply.ffree = v.f_ffree;
            reply.fsid[0] = st.st_dev;
            reply.flags = data ? 0x1000 : 0x5001; /* local, root filesystem read-only */
            strcpy(reply.format, "apfs");
            strcpy(reply.mount, data ? "/private/var" : "/");
            strcpy(reply.device, data ? "/dev/disk0s1s2" : "/dev/disk0s1s1");
            void *out = arm_exec_a64_image_pointer(regs[1], sizeof reply, 2);
            if (!out) return ios_bsd_result64(regs, flags, -14);
            memcpy(out, &reply, sizeof reply);
            return ios_bsd_result64(regs, flags, 0);
        }
        case 74: { /* mprotect on 16 KiB guest pages */
            uint64_t addr = regs[0], size = regs[1];
            if ((addr & 16383u) || size > UINT64_MAX-16383)
                return ios_bsd_result64(regs, flags, -22);
            size = (size+16383) & ~UINT64_C(16383);
            if (size > UINT64_MAX-addr) return ios_bsd_result64(regs, flags, -22);
            unsigned prot = regs[2] & 7u;
            if (prot & 6) prot |= 1;
            int error = size ? arm_exec_a64_image_protect(addr, size, prot) : 0;
            return ios_bsd_result64(regs, flags, -error);
        }
        case 338: case 339: case 340: case 470:
            return ios_bsd_result64(regs, flags, ios_file_stat64(regs, regs[16]));
        case 336:
            if (regs[0] == 8) { /* PROC_INFO_CALL_DIRTYCONTROL: jetsam dirty-state tracking */
                static uint32_t dirty; /* TRACKED 1, ALLOWS_IDLE_EXIT 2, DIRTY 4, DEFERRED 8 */
                if ((uint32_t)regs[1] != (uint32_t)getpid()) return ios_bsd_result64(regs, flags, -3);
                switch (regs[2]) {
                case 1: /* TRACK; arg is PROC_DIRTY_TRACK | ALLOW_IDLE_EXIT | DEFER */
                    if (regs[3] & ~7u) return ios_bsd_result64(regs, flags, -22);
                    dirty = (dirty & 4) | 1 | (regs[3] & 2) | (regs[3] & 4 ? 8 : 0);
                    return ios_bsd_result64(regs, flags, 0);
                case 2: case 3: /* SET / CLEAR the dirty bit of a tracked process */
                    if (!(dirty & 1)) return ios_bsd_result64(regs, flags, -22);
                    dirty = regs[2] == 2 ? dirty | 4 : dirty & ~4u;
                    return ios_bsd_result64(regs, flags, 0);
                case 4: return ios_bsd_result64(regs, flags, dirty); /* GET */
                case 5: case 6: return ios_bsd_result64(regs, flags, 0); /* pressured exit on/off */
                default: return ios_bsd_result64(regs, flags, -22);
                }
            }
            if (regs[0] == 5 && regs[2] == 2) { /* PROC_SELFSET_THREADNAME */
                uint32_t n = regs[5];
                if ((uint32_t)regs[1] != (uint32_t)getpid()) return ios_bsd_result64(regs, flags, -22);
                if (n >= 64) return ios_bsd_result64(regs, flags, -63);
                const void *src = arm_exec_a64_image_pointer(regs[4], n, 1);
                if (n && !src) return ios_bsd_result64(regs, flags, -14);
                uint32_t port = ios_current_thread_port(arm_exec_a64_image_tid(), 0);
                if (!port) return ios_bsd_result64(regs, flags, -12);
                char *name = ios_ports[(port >> 8)-1].thread_name;
                if (n) memcpy(name, src, n);
                name[n] = 0;
                if (trace) fprintf(stderr, "[ios] thread %u name=%s\n", arm_exec_a64_image_tid(), name);
                return ios_bsd_result64(regs, flags, 0);
            }
            if (regs[0] == 2 && regs[2] == 3) { /* PROC_PIDTBSDINFO */
                uint32_t info[34] = {0}, shortinfo[16];
                int result = ios_short_bsdinfo(regs[1],regs[5],shortinfo,1);
                if (result < 0) return ios_bsd_result64(regs,flags,result);
                if (regs[5] < sizeof info) return ios_bsd_result64(regs,flags,-12);
                info[0] = shortinfo[8];
                info[1] = shortinfo[3];
                info[3] = shortinfo[0];
                info[4] = shortinfo[1];
                memcpy(info+5,shortinfo+9,6*sizeof(uint32_t));
                memcpy(info+12,ios_proc_comm,sizeof ios_proc_comm);
                const char *name = strrchr(ios_main_member,'/');
                snprintf((char *)(info+16),32,"%s",name ? name+1 : ios_proc_comm);
                info[24] = ios_nofile_default;
                info[25] = shortinfo[2];
                info[27] = UINT32_MAX;
                uint64_t start[] = {ios_proc_start.tv_sec, ios_proc_start.tv_nsec/1000};
                memcpy(info+30,start,sizeof start);
                void *out = arm_exec_a64_image_pointer(regs[4],sizeof info,2);
                if (!out) return ios_bsd_result64(regs,flags,-14);
                memcpy(out,info,sizeof info);
                return ios_bsd_result64(regs,flags,sizeof info);
            }
            if (regs[0] == 2 && regs[2] == 11) { /* PROC_PIDPATHINFO */
                int32_t size = (int32_t)regs[5];
                if (size < 1024) return ios_bsd_result64(regs,flags,-12);
                if (size > 4096) return ios_bsd_result64(regs,flags,-84);
                char path[4096];
                int error = ios_process_path((pid_t)regs[1],path,size);
                if (error) return ios_bsd_result64(regs,flags,error);
                char *out = arm_exec_a64_image_pointer(regs[4],size,2);
                if (!out) return ios_bsd_result64(regs,flags,-14);
                size_t used = strlen(path)+1;
                memcpy(out,path,used);
                memset(out+used,0,size-used);
                return ios_bsd_result64(regs,flags,0);
            }
            if (regs[0] == 2 && regs[2] == 13) {
                uint32_t fields[16];
                int result = ios_short_bsdinfo(regs[1], regs[5], fields, 1);
                if (result > 0) {
                    void *out = arm_exec_a64_image_pointer(regs[4], sizeof fields, 2);
                    if (!out) result = -14;
                    else memcpy(out, fields, sizeof fields);
                }
                return ios_bsd_result64(regs, flags, result);
            }
            if (regs[0] == 2 && regs[2] == 17) {
                if (regs[1] != (uint32_t)getpid()) return ios_bsd_result64(regs, flags, -3);
                uint64_t info[7] = {0, 0, ios_process_uniqueid, 1};
                if (regs[5] < sizeof info) return ios_bsd_result64(regs, flags, -12);
                void *out = arm_exec_a64_image_pointer(regs[4], sizeof info, 2);
                if (!out) return ios_bsd_result64(regs, flags, -14);
                memcpy(info, ios_main_uuid, sizeof ios_main_uuid);
                memcpy(out, info, sizeof info);
                return ios_bsd_result64(regs, flags, sizeof info);
            }
            if (regs[0] == 2 && regs[2] == 8)
                return ios_bsd_result64(regs, flags, ios_region_path64(regs));
            break;
        case 361: { /* bsdthread_terminate */
            uint64_t base = regs[0], size = regs[1];
            if (size && base) {
                uint64_t first = base & ~UINT64_C(16383);
                if (size > UINT64_MAX-base || base+size > UINT64_MAX-16383)
                    return ios_bsd_result64(regs, flags, -22);
                if (arm_exec_a64_image_tid() == 1) {
                    size = (size-1) & ~UINT64_C(16383);
                    if (size && arm_exec_a64_image_protect(first, size, 0))
                        return ios_bsd_result64(regs, flags, -22);
                } else ios_vm_unmap64(first, ((base+size+16383) & ~UINT64_C(16383))-first);
            }
            if (regs[3]) {
                if (!ios_port_is(regs[3], IOS_SEMAPHORE)) return ios_bsd_result64(regs, flags, -22);
                ios_semaphore_signal(regs[3], 0);
            }
            if (ios_port_is(regs[2], IOS_THREAD)) ios_ports[(regs[2] >> 8)-1].send_refs--;
            uint32_t retired = ios_current_thread_port(arm_exec_a64_image_tid(), 0);
            if (retired) ios_ports[(retired >> 8)-1].thread_id = 0;
            return 2; /* retire this execution context */
        }
        case 360: {
            uint64_t stack = regs[2], self = regs[3], sp = stack;
            uint32_t options = regs[4];
            uint64_t base = 0, extent = 0;
            if (!ios_pthread.registered) return ios_bsd_result64(regs, flags, -22);
            if (!(options & 0x01000000)) {
                if (stack > UINT64_MAX - ios_pthread.size - 32767)
                    return ios_bsd_result64(regs, flags, -12);
                extent = (stack + ios_pthread.size + 32767) & ~UINT64_C(16383);
                base = arm_exec_a64_image_allocate(0, extent, 16383, 3, 1);
                if (!base) return ios_bsd_result64(regs, flags, -12);
                if (arm_exec_a64_image_protect(base, 16384, 0)) {
                    ios_vm_unmap64(base, extent);
                    return ios_bsd_result64(regs, flags, -12);
                }
                sp = self = base + 16384 + stack;
            }
            uint32_t port = ios_port_acquire(IOS_THREAD);
            uint64_t tls = ios_pthread.tsd_offset ? self + ios_pthread.tsd_offset : 0;
            uint64_t args[] = {self, port, regs[0], regs[1], stack,
                               options | (tls ? 0x10000000 : 0)};
            int tid = port ? arm_exec_a64_image_thread(ios_pthread.start, sp & ~UINT64_C(15), args, tls) : -1;
            if (tid < 0) {
                if (port) ios_ports[(port >> 8)-1].send_refs = 0;
                if (base) ios_vm_unmap64(base, extent);
                return ios_bsd_result64(regs, flags, -35);
            }
            ios_ports[(port >> 8)-1].thread_id = tid;
            return ios_bsd_result64(regs, flags, self);
        }
        case 366: { /* bsdthread_register */
            if (ios_pthread.registered || regs[2] > 65536)
                return ios_bsd_result64(regs, flags, -22);
            struct ios_pthread_registration registration = {
                .start = regs[0], .workqueue_start = regs[1], .size = regs[2],
                .queue_offset = regs[5], .registered = 1
            };
            if (regs[3] && regs[4]) {
                uint8_t data[28] = {0};
                size_t n = regs[4] < sizeof data ? regs[4] : sizeof data;
                void *guest = arm_exec_a64_image_pointer(regs[3], n, 3);
                if (!guest) return ios_bsd_result64(regs, flags, -14);
                memcpy(data, guest, n);
                ios_pthread_registration_data(&registration, data);
                memcpy(guest, data, n);
            }
            ios_pthread = registration;
            return ios_bsd_result64(regs, flags, ios_pthread_features);
        }
        case 301: case 302:
            return ios_mutex64(regs, flags);
        case 332: { /* __pthread_markcancel */
            uint32_t name = regs[0];
            if (!ios_port_is(name,IOS_THREAD)) return ios_bsd_result64(regs,flags,-3);
            struct ios_port *t = &ios_ports[(name>>8)-1];
            if (!t->canceled && !t->cancel_pending) {
                t->cancel_pending = 1;
                if (!t->cancellation_disabled && (t->cv_address || t->cancelable_wait))
                    arm_exec_a64_image_wake_port(name ^ 1u);
            }
            return ios_bsd_result64(regs,flags,0);
        }
        case 333: { /* __pthread_canceled */
            uint32_t name = ios_current_thread_port(arm_exec_a64_image_tid(),0);
            if (!name) return ios_bsd_result64(regs,flags,-12);
            struct ios_port *t = &ios_ports[(name>>8)-1];
            if (regs[0] == 1 || regs[0] == 2) t->cancellation_disabled = regs[0] == 2;
            else if (!t->cancellation_disabled && t->cancel_pending && !t->canceled) {
                t->cancel_pending = 0;
                t->canceled = 1;
            } else return ios_bsd_result64(regs,flags,-22);
            return ios_bsd_result64(regs,flags,0);
        }
        case 334: case 423: { /* __semwait_signal and its noncancelable variant */
            uint32_t cond = regs[0], mutex = regs[1];
            if (trace && regs[2] && regs[4] == 0 && regs[5] == 10000000) {
                static unsigned seen, shown;
                if (++seen > 300 && shown < 10 && seen % 97 == 0) {
                    shown++;
                    fprintf(stderr, "[ios] 10 ms sleep from:");
                    for (uint64_t fp = regs[29], n = 0; n < 12; n++) {
                        const uint8_t *frame = arm_exec_a64_image_pointer(fp, 16, 1);
                        if (!frame) break;
                        fprintf(stderr, " %#llx", (unsigned long long)read_le64(frame+8));
                        if (read_le64(frame) <= fp) break;
                        fp = read_le64(frame);
                    }
                    fputc('\n', stderr);
                }
            }
            { static int said; if (said < 12 && trace) { said++; fprintf(stderr, "[ios] semwait cond=%#llx mutex=%#llx timeout=%llu relative=%llu sec=%llu nsec=%llu\n", (unsigned long long)regs[0], (unsigned long long)regs[1], (unsigned long long)regs[2], (unsigned long long)regs[3], (unsigned long long)regs[4], (unsigned long long)regs[5]); } }
            uint32_t name = ios_current_thread_port(arm_exec_a64_image_tid(),0);
            if (!name) return ios_bsd_result64(regs,flags,-12);
            struct ios_port *t = &ios_ports[(name>>8)-1];
            if ((!cond || t->semaphore_wait != cond) &&
                (!ios_port_is(cond,IOS_SEMAPHORE) || ios_ports[(cond>>8)-1].semaphore_destroyed ||
                 (mutex && (!ios_port_is(mutex,IOS_SEMAPHORE) || ios_ports[(mutex>>8)-1].semaphore_destroyed))))
                return ios_bsd_result64(regs,flags,-22);
            if (!t->semaphore_granted && (t->ulock_timed_out ||
                (regs[16] == 334 && t->cancel_pending && !t->cancellation_disabled))) {
                int error = t->ulock_timed_out ? -60 : -4;
                t->semaphore_wait = 0;
                t->cancelable_wait = 0;
                t->ulock_woken = t->ulock_timed_out = 0;
                t->ulock_deadline = 0;
                return ios_bsd_result64(regs,flags,error);
            }
            int truncated = regs[2] && regs[4] > UINT32_MAX;
            int first = !t->semaphore_wait;
            if (first) {
                uint64_t delay = 0;
                if (regs[2]) {
                    uint32_t nsec = truncated ? 0 : (uint32_t)regs[5];
                    if (nsec >= 1000000000) return ios_bsd_result64(regs,flags,-22);
                    delay = (truncated ? UINT32_MAX : regs[4])*UINT64_C(1000000000)+nsec;
                    if (!regs[3]) {
                        uint64_t wall = ios_clock_ns(CLOCK_REALTIME);
                        delay = delay > wall ? delay-wall : 0;
                    }
                }
                if (regs[2] && !ios_ports[(cond>>8)-1].semaphore_count) {
                    if (!delay) {
                        if (mutex) ios_semaphore_signal(mutex,0);
                        return ios_bsd_result64(regs,flags,-60);
                    }
                    t->ulock_deadline = ios_clock_ns(CLOCK_MONOTONIC)+delay;
                    if (t->ulock_deadline < ios_next_ulock) ios_next_ulock = t->ulock_deadline;
                }
            }
            ios_semaphore_wait(cond,regs);
            if (first && mutex) ios_semaphore_signal(mutex,0);
            t->cancelable_wait = t->semaphore_wait && regs[16] == 334;
            if (t->semaphore_wait) return 0;
            t->ulock_deadline = 0;
            return ios_bsd_result64(regs,flags,regs[0] ? -22 : truncated ? -4 : 0);
        }
        case 305: { /* psynch_cvwait */
            uint32_t sequence = (uint32_t)regs[1] & ~255u;
            uint32_t completed = (regs[1] >> 32) & ~255u;
            if ((int32_t)(sequence-completed) <= 0)
                return ios_bsd_result64(regs,flags,-22);
            uint32_t name = ios_current_thread_port(arm_exec_a64_image_tid(),0);
            if (!name) return ios_bsd_result64(regs,flags,-12);
            struct ios_port *t = &ios_ports[(name>>8)-1];
            if (t->ulock_woken) {
                int result = t->ulock_timed_out ? -60 : 0;
                if (result && sequence == completed+256) result -= 256;
                t->cv_address = 0;
                t->ulock_woken = t->ulock_timed_out = 0;
                return ios_bsd_result64(regs,flags,result);
            }
            if (t->cancel_pending && !t->cancellation_disabled) {
                t->cv_address = 0;
                t->ulock_deadline = 0;
                return ios_bsd_result64(regs,flags,-4);
            }
            if (!t->cv_address) {
                if (regs[3]) {
                    uint64_t drop[17] = {regs[3],(uint32_t)regs[4],regs[4]>>32,0,regs[5],[16]=302};
                    uint32_t drop_flags = 0;
                    ios_mutex64(drop,&drop_flags);
                    if (drop_flags & (1u<<29)) return ios_bsd_result64(regs,flags,-(int)drop[0]);
                }
                t->cv_address = regs[0];
                t->cv_sequence = sequence;
                uint64_t ns = regs[7] & 0x3fffffff;
                if (regs[6] || ns) {
                    uint64_t now = ios_clock_ns(CLOCK_MONOTONIC);
                    t->ulock_deadline = regs[6] > (UINT64_MAX-now-ns)/1000000000 ?
                                        UINT64_MAX : now + regs[6]*1000000000 + ns;
                    if (t->ulock_deadline < ios_next_ulock) ios_next_ulock = t->ulock_deadline;
                }
            }
            arm_exec_a64_image_wait_port(name ^ 1u);
            return 0;
        }
        case 303: case 304: { /* psynch_cvbroad / psynch_cvsignal */
            uint32_t latest = (uint32_t)regs[1] & ~255u;
            uint32_t completed = (regs[1] >> 32) & ~255u;
            int broadcast = regs[16] == 303;
            uint32_t target = broadcast ? 0 : regs[3], earliest = 0, count = 0;
            if (target && !ios_port_is(target,IOS_THREAD)) return ios_bsd_result64(regs,flags,-3);
            for (uint32_t i = 0; i < ios_port_count; i++) {
                struct ios_port *t = &ios_ports[i];
                uint32_t name = ((i+1)<<8)|3;
                if (t->cv_address != regs[0] || t->ulock_woken ||
                    (target && target != name) || (int32_t)(latest-t->cv_sequence) < 0) continue;
                if (!broadcast) {
                    if (!earliest || (int32_t)(t->cv_sequence-ios_ports[earliest-1].cv_sequence)<0)
                        earliest = i+1;
                    continue;
                }
                t->ulock_woken = 1;
                t->ulock_deadline = 0;
                arm_exec_a64_image_wake_port(name ^ 1u);
                count += 256;
            }
            if (earliest) {
                ios_ports[earliest-1].ulock_woken = 1;
                ios_ports[earliest-1].ulock_deadline = 0;
                arm_exec_a64_image_wake_port((earliest<<8)|2);
                count = 256;
            }
            if (!count && completed != latest) break; /* pending prepost */
            return ios_bsd_result64(regs,flags,count | (completed+count == latest));
        }
        case 306: case 307: case 308:
            return ios_rwlock64(regs, flags);
        case 515: case 516: { /* ulock_wait / ulock_wake */
            uint32_t op = regs[0], code = op & 255;
            uint64_t address = regs[1];
            int wait = regs[16] == 515, result = 0;
            uint32_t mask = wait ? 0x010100ff : 0x010003ff;
            if ((op & ~mask) || (code != 1 && code != 2) || !address ||
                (wait && (address & 3)) || (!wait && (op & 0x300) == 0x300))
                result = -22;
            else if (!wait && (op & 0x200) && !ios_port_is(regs[2], IOS_THREAD)) result = -3;
            else if (wait) {
                uint32_t name = ios_current_thread_port(arm_exec_a64_image_tid(), 0);
                if (!name) result = -12;
                else {
                    struct ios_port *thread = &ios_ports[(name >> 8)-1];
                    const uint8_t *word = arm_exec_a64_image_pointer(address, 4, 1);
                    if (thread->ulock_woken) {
                        thread->ulock_address = 0;
                        thread->ulock_woken = 0;
                        for (uint32_t i = 0; i < ios_port_count; i++)
                            if (ios_ports[i].ulock_address == address) result++;
                        if (thread->ulock_timed_out) result = -60;
                        thread->ulock_timed_out = 0;
                    } else if (!word) result = -14;
                    else if (read_le32(word) == regs[2] && code == 2 &&
                             ((uint32_t)regs[2] | 3u) != UINT32_MAX &&
                             !ios_port_is((uint32_t)regs[2] | 3u, IOS_THREAD)) result = -105;
                    else if (read_le32(word) == regs[2]) {
                        thread->ulock_address = address;
                        thread->ulock_opcode = code;
                        if ((uint32_t)regs[3]) {
                            thread->ulock_deadline = ios_clock_ns(CLOCK_MONOTONIC) +
                                                     (uint64_t)(uint32_t)regs[3] * 1000;
                            if (thread->ulock_deadline < ios_next_ulock)
                                ios_next_ulock = thread->ulock_deadline;
                        }
                        /* Thread-private scheduler key outside the Mach port namespace. */
                        arm_exec_a64_image_wait_port(name ^ 1u);
                        return 0;
                    }
                }
            } else {
                result = -2;
                for (uint32_t i = 0; i < ios_port_count; i++) {
                    struct ios_port *thread = &ios_ports[i];
                    if (thread->ulock_address != address) continue;
                    if (thread->ulock_opcode != code) { result = -33; break; }
                    uint32_t name = ((i+1) << 8) | 3;
                    if (!(op & 0x100) && (op & 0x200) && name != regs[2]) {
                        result = -37;
                        continue;
                    }
                    if (!thread->ulock_woken) {
                        thread->ulock_woken = 1;
                        thread->ulock_deadline = 0;
                        arm_exec_a64_image_wake_port(name ^ 1u);
                        result = 0;
                        if (!(op & 0x100)) break;
                    }
                }
            }
            if (result < 0 && (op & 0x01000000)) {
                *flags &= ~(1u << 29);
                regs[0] = (uint32_t)result;
                return 0;
            }
            return ios_bsd_result64(regs, flags, result);
        }
        case 121: case 412: { /* writev, writev_nocancel */
            uint32_t fd = regs[0], count = regs[2];
            if (fd >= ios_nofile_default || !ios_fds[fd]) return ios_bsd_result64(regs, flags, -9);
            if (ios_fd_guards[fd].attrs & 16) return ios_fd_guard_violation(fd, "writev");
            if (!count || count > 1024) return ios_bsd_result64(regs, flags, -22);
            if (ios_necp_fd[fd]) return ios_bsd_result64(regs, flags, -6);
            const uint8_t *list = arm_exec_a64_image_pointer(regs[1], count*16, 1);
            if (!list) return ios_bsd_result64(regs, flags, -14);
            struct iovec vec[count];
            uint64_t total = 0;
            for (unsigned i = 0; i < count; i++, list += 16) {
                uint64_t length = read_le64(list+8);
                if (length > INT64_MAX-total) return ios_bsd_result64(regs, flags, -22);
                total += length;
                vec[i].iov_len = length;
                vec[i].iov_base = length ? arm_exec_a64_image_pointer(read_le64(list), length, 1) : NULL;
                if (length && !vec[i].iov_base) return ios_bsd_result64(regs, flags, -14);
            }
            ssize_t n = writev(ios_fds[fd]-1, vec, count);
            return ios_bsd_result64(regs, flags, n < 0 ? (errno == EAGAIN ? -35 : -errno) : n);
        }
        case 478: { /* bsdthread_ctl, asynchronous dispatch QoS overrides */
            uint32_t cmd = regs[0];
            if (cmd == 0x40 || cmd == 0x80 || cmd == 0x401 || cmd == 0x400) {
                int explicit = cmd == 0x40 || cmd == 0x80;
                if (cmd == 0x80 && regs[3]) return ios_bsd_result64(regs, flags, -22);
                if (!ios_port_is(regs[1], IOS_THREAD)) return ios_bsd_result64(regs, flags, -3);
                struct ios_port *thread = &ios_ports[(regs[1] >> 8)-1];
                if (!explicit && !thread->workq_base) return ios_bsd_result64(regs, flags, -1);
                uint64_t resource = cmd == 0x400 ? 0 : cmd == 0x80 ? regs[2] : regs[3];
                if (cmd == 0x400 && regs[3]) {
                    const uint8_t *owner = arm_exec_a64_image_pointer(regs[3], 4, 1);
                    if (!owner) return ios_bsd_result64(regs, flags, -14);
                    if ((read_le32(owner) | 3u) != (uint32_t)regs[1])
                        return ios_bsd_result64(regs, flags, -70); /* ESTALE */
                }
                struct ios_qos_override **link = &thread->overrides;
                while (*link && ((*link)->resource != resource || !!(*link)->explicit_refs != explicit))
                    link = &(*link)->next;
                if (cmd == 0x80) {
                    if (*link && !--(*link)->explicit_refs) {
                        struct ios_qos_override *done = *link;
                        *link = done->next;
                        free(done);
                    }
                    return ios_bsd_result64(regs, flags, 0);
                }
                if (!*link) {
                    *link = calloc(1, sizeof **link);
                    if (!*link) return ios_bsd_result64(regs, flags, -12);
                    (*link)->resource = resource;
                }
                unsigned qos = ((uint32_t)regs[2] >> 8) & 63;
                if (explicit) (*link)->explicit_refs++;
                if (qos > (*link)->qos) (*link)->qos = qos;
                return ios_bsd_result64(regs, flags, 0);
            }
            if (cmd != 0x200 && cmd != 0x402) break;
            int all = cmd == 0x200 || regs[1];
            if ((cmd == 0x200 && regs[1]) || (all && regs[2]) || regs[3])
                return ios_bsd_result64(regs, flags, -22);
            uint32_t port = ios_current_thread_port(arm_exec_a64_image_tid(), 0);
            if (!port || !ios_ports[(port >> 8)-1].workq_base) return ios_bsd_result64(regs, flags, -1);
            struct ios_qos_override **link = &ios_ports[(port >> 8)-1].overrides;
            while (*link) {
                struct ios_qos_override *o = *link;
                if (!o->explicit_refs && (all || o->resource == regs[2])) {
                    *link = o->next;
                    free(o);
                } else link = &o->next;
            }
            return ios_bsd_result64(regs, flags, 0);
        }
        case 374: {
            int result;
            if (ios_workq_kevent(regs, regs[7], 1, &result)) break;
            if (result >= 0) {
                int error = ios_workq_worker(ios_pthread.manager_priority, 1, NULL);
                if (error) result = error;
            }
            return ios_bsd_result64(regs, flags, result);
        }
        case 367: case 368: {
            if (regs[16] == 368 && regs[0] == 0x20) {
                int count = (int32_t)regs[2];
                if (!ios_pthread.workqueue_open || count <= 0) return ios_bsd_result64(regs, flags, -22);
                while (count--) {
                    int error = ios_workq_worker(regs[3], 0, NULL);
                    if (error) return ios_bsd_result64(regs, flags, error);
                }
                return ios_bsd_result64(regs, flags, 0);
            }
            if (regs[16] == 368 && regs[0] == 4) {
                uint32_t port = ios_current_thread_port(arm_exec_a64_image_tid(), 0);
                if (!port || !ios_ports[(port >> 8)-1].workq_base)
                    return ios_bsd_result64(regs, flags, -22);
                ios_ports[(port >> 8)-1].worker_idle = 1;
                return 4;
            }
            if (regs[16] == 368 && regs[0] == 0x40) {
                uint32_t port = ios_current_thread_port(arm_exec_a64_image_tid(), 0);
                if (!port || !ios_ports[(port >> 8)-1].workq_base)
                    return ios_bsd_result64(regs, flags, -22);
                if (regs[1] && regs[2]) {
                    uint64_t request[] = {UINT32_MAX, regs[1], regs[2], regs[1], regs[2]};
                    int result;
                    if (ios_workq_kevent(request, 0x23, 1, &result)) break;
                    if (result) return ios_bsd_result64(regs, flags, result);
                }
                ios_ports[(port >> 8)-1].worker_idle = 1;
                if (port != ios_pthread.manager_port) return 4;
                int error = ios_workq_worker(ios_pthread.manager_priority, 1, NULL);
                if (error) return ios_bsd_result64(regs, flags, error);
                return ios_ports[(ios_pthread.manager_port >> 8)-1].worker_idle ? 4 : 3;
            }
            int error = ios_workq_init(regs[16], regs[0], regs[2], regs[3]);
            if (error < 0) break;
            return ios_bsd_result64(regs, flags, -error);
        }
        case 381: { /* __mac_syscall("Sandbox", container_path_for_pid, args) */
            char policy[1024];
            int error = ios_path64(regs[0], policy);
            if (error) return ios_bsd_result64(regs, flags, error);
            if (trace) fprintf(stderr, "[ios] mac_syscall policy=%s call=%u\n",
                               policy, (unsigned)regs[1]);
            if (luna_streq(policy, "Sandbox") && (regs[1]==1 || regs[1]==22)) {
                /* sandbox_apply's named form has a name and optional parameter blob. */
                int install=regs[1]==1;
                if (install && ios_main_manifest) return ios_bsd_result64(regs,flags,-1);
                const uint8_t *args=arm_exec_a64_image_pointer(regs[2],install?32:8,1);
                if (install && args && (read_le64(args+8) || read_le64(args+16) || read_le64(args+24)))
                    break;
                char name[1024];
                error=args ? ios_string64(read_le64(args),name,sizeof name) : -14;
                if (!error) error=ios_sandbox_named_profile(name,install);
                return ios_bsd_result64(regs,flags,error);
            }
            if (luna_streq(policy, "Sandbox") && regs[1] == 5) {
                /* sandbox_extension_issue_file(class, path, flags): the token is written to the
                 * caller's buffer. The application owns its container, so the grant is the token. */
                const uint8_t *args = arm_exec_a64_image_pointer(regs[2], 40, 1);
                if (!args) return ios_bsd_result64(regs, flags, -14);
                char klass[256], target[1024], token[1400];
                error = ios_string64(read_le64(args), klass, sizeof klass);
                if (!error) error = ios_path64(read_le64(args+16), target);
                if (error) return ios_bsd_result64(regs, flags, error);
                int length = snprintf(token, sizeof token, "%016llx;00000000;00000000;00000000;00000000;%s;%s",
                                      (unsigned long long)getpid() * 2654435761u, klass, target);
                char *out = length > 0 ? arm_exec_a64_image_pointer(read_le64(args+32), length+1, 2) : NULL;
                if (!out) return ios_bsd_result64(regs, flags, -14);
                memcpy(out, token, length+1);
                return ios_bsd_result64(regs, flags, 0);
            }
            if (luna_streq(policy, "Sandbox") && regs[1] == 2) {
                const uint8_t *check = arm_exec_a64_image_pointer(regs[2], 48, 1);
                if (!check) return ios_bsd_result64(regs, flags, -14);
                if (trace) {
                    char op[256] = "";
                    if (read_le64(check+16)) ios_string64(read_le64(check+16), op, sizeof op - 1);
                    char what[256] = "";
                    if (read_le64(check+32)) ios_string64(read_le64(check+32), what, sizeof what - 1);
                    fprintf(stderr, "[ios] sandbox query op=%s filter=%llu name=%s\n",
                            op, (unsigned long long)read_le64(check+24), what);
                }
                if (read_le64(check+8) != (uint32_t)getpid()) break;
                if (!read_le64(check+16) && !read_le64(check+24)) {
                    /* A null operation queries whether the process has a profile. */
                    void *out = arm_exec_a64_image_pointer(read_le64(check),8,2);
                    if (!out) return ios_bsd_result64(regs,flags,-14);
                    uint64_t sandboxed = ios_main_manifest || ios_sandbox.data;
                    memcpy(out,&sandboxed,sizeof sandboxed);
                    return ios_bsd_result64(regs,flags,0);
                }
                char operation[1024], service[1024];
                error = ios_path64(read_le64(check+16), operation);
                if (trace && !error) fprintf(stderr,"[ios] sandbox check %s filter=%llu\n",operation,
                                             (unsigned long long)read_le64(check+24));
                uint64_t filter = read_le64(check+24);
                if (filter != 6 && filter != 28 && filter != 34) break;
                if (!error) error = ios_path64(read_le64(check+32), service);

                if (error) return ios_bsd_result64(regs, flags, error);
                /* Literal allow rules from the iOS 10 container profile. */
                uint64_t denied = 0;
                if (ios_sandbox.data) {
                    unsigned op;
                    if (filter==6 && luna_streq(operation, "mach-lookup")) op=77;
                    else if (filter==34 && luna_streq(operation, "system-info")) op=122;
                    else if (filter==28 && luna_streq(operation, "user-preference-read")) op=93;
                    else if (filter==28 && luna_streq(operation, "user-preference-write")) op=94;
                    else break;
                    int decision=ios_sandbox_decision(op,filter,service);
                    if (decision<0) return ios_bsd_result64(regs,flags,decision);
                    denied=decision;
                } else if (filter == 34) {
                    if (strcmp(operation,"system-info") || strcmp(service,"net.link.addr")) break;
                    /* The application container cannot read the hardware link address. */
                    denied = 1;
                } else if (filter == 28) {
                    if (ios_main_manifest && ios_public_preference(service)) {
                        if (luna_streq(operation, "user-preference-write")) {
                            denied = 1;
                            for (uint32_t i=0; i<plist_array_get_size(ios_shared_preference_writes); i++) {
                                plist_t item = plist_array_get_item(ios_shared_preference_writes,i);
                                const char *name = plist_get_string_ptr(item,NULL);
                                if (name && !strcmp(name,service)) { denied = 0; break; }
                            }
                        } else if (strcmp(operation,"user-preference-read")) break;
                    } else if (strcmp(operation,"user-preference-read") ||
                               strcmp(service,"com.apple.Accessibility")) break;
                } else if (strcmp(operation,"mach-lookup") ||
                           (strcmp(service,"com.apple.cfprefsd.daemon") &&
                            strcmp(service,"com.apple.cfprefsd.agent") &&
                            strcmp(service,"com.apple.lsd.mapdb") &&
                            strcmp(service,"com.apple.logd") &&
                            strcmp(service,"com.apple.system.logger"))) break;
                void *out = arm_exec_a64_image_pointer(read_le64(check), 8, 2);
                if (!out) return ios_bsd_result64(regs, flags, -14);
                memcpy(out, &denied, sizeof denied);
                return ios_bsd_result64(regs, flags, 0);
            }
            if (regs[1] != 4 || strcmp(policy, "Sandbox")) break;
            const uint8_t *args = arm_exec_a64_image_pointer(regs[2], 24, 1);
            if (!args) return ios_bsd_result64(regs, flags, -14);
            if (read_le64(args) != (uint32_t)getpid()) return ios_bsd_result64(regs, flags, -3);
            const char *path = ios_host_data_virtual();
            size_t length = strlen(path)+1;
            if (read_le64(args+16) < length) return ios_bsd_result64(regs, flags, -34);
            void *out = arm_exec_a64_image_pointer(read_le64(args+8), length, 2);
            if (!out) return ios_bsd_result64(regs, flags, -14);
            memcpy(out, path, length);
            return ios_bsd_result64(regs, flags, 0);
        }
        case 96: case 100: { /* setpriority / getpriority */
            if ((uint32_t)regs[0] != 6) break; /* PRIO_DARWIN_ROLE */
            uint32_t pid = regs[1];
            if (pid && pid != (uint32_t)getpid())
                return ios_bsd_result64(regs, flags, pid == 1 || pid == ios_notify_pid() ||
                                       pid == ios_springboard_pid() ? -1 : -3);
            if (regs[16] == 100) return ios_bsd_result64(regs, flags, ios_application_role);
            if ((uint32_t)regs[2] > 5) return ios_bsd_result64(regs, flags, -22);
            ios_application_role = (uint32_t)regs[2];
            return ios_bsd_result64(regs, flags, 0);
        }
        case 372: return ios_bsd_result64(regs, flags, arm_exec_a64_image_tid());
        case 331: return ios_bsd_result64(regs, flags, -ios_disable_threadsignal(arm_exec_a64_image_tid()));
        case 327: return ios_bsd_result64(regs, flags, 0); /* no set-ID exec */
        case 500: {
            uint64_t len = regs[1];
            if (len > 256) return ios_bsd_result64(regs, flags, -5);
            if (!len) return ios_bsd_result64(regs, flags, 0);
            void *dst = arm_exec_a64_image_pointer(regs[0], len, 2);
            if (!dst) return ios_bsd_result64(regs, flags, -14);
            return ios_bsd_result64(regs, flags, getentropy(dst, len) ? -5 : 0);
        }
        case 294: {
            void *out = arm_exec_a64_image_pointer(regs[0], 8, 2);
            if (!ios_shared_region) return ios_bsd_result64(regs, flags, -12);
            if (!out) return ios_bsd_result64(regs, flags, -14);
            memcpy(out, &ios_shared_region, 8);
            return ios_bsd_result64(regs, flags, 0);
        }
        case -26: regs[0] = ios_port_acquire(IOS_REPLY); return 0;
        case -93: case -94: case -95: { /* mk_timer_arm / mk_timer_cancel / mk_timer_arm_leeway */
            uint32_t name = regs[0], index = name>>8;
            /* arm_leeway(name, flags, expire, leeway, result): the deadline is the third argument. */
            if ((int32_t)regs[16] == -95) { regs[1] = regs[2]; regs[16] = (uint64_t)(int64_t)-93; }
            if ((name&255) != 3 || !index || index > ios_port_count ||
                ios_ports[index-1].kind == IOS_PORT_UNUSED) { regs[0] = 15; return 0; }
            if (!ios_port_is(name,IOS_RECEIVE)) { regs[0] = 17; return 0; }
            struct ios_port *timer = &ios_ports[index-1];
            if (!timer->timer) { regs[0] = 4; return 0; }
            if (timer->timer_armed && timer->timer_deadline == ios_next_timer) ios_next_timer = 0;
            if ((int32_t)regs[16] == -93) {
                timer->timer_armed = 1;
                timer->timer_deadline = regs[1];
                if (regs[1] < ios_next_timer) ios_next_timer = regs[1];
            } else {
                uint64_t armed = timer->timer_armed ? timer->timer_deadline : 0;
                timer->timer_armed = 0;
                if (regs[1]) {
                    void *out = arm_exec_a64_image_pointer(regs[1],sizeof armed,2);
                    if (!out) { regs[0] = 1; return 0; }
                    memcpy(out,&armed,sizeof armed);
                }
            }
            regs[0] = 0;
            return 0;
        }
        case -91: regs[0] = ios_timer_create(); return 0;
        case -92: regs[0] = ios_drop_receive(regs[0], 1); return 0;
        case -33: case -34:
            regs[0] = ios_semaphore_signal(regs[0], (int32_t)regs[16] == -34);
            return 0;
        case -36: return ios_semaphore_wait(regs[0], regs);
        case -38: { /* semaphore_timedwait_trap(semaphore, seconds, nanoseconds) */
            uint32_t sem_name = regs[0];
            uint32_t thread_name = ios_current_thread_port(arm_exec_a64_image_tid(),0);
            if (!thread_name) { regs[0] = 3; return 0; }
            struct ios_port *t = &ios_ports[(thread_name>>8)-1];
            if (!t->semaphore_granted && t->ulock_timed_out) {
                t->semaphore_wait = 0;
                t->ulock_woken = t->ulock_timed_out = 0;
                t->ulock_deadline = 0;
                regs[0] = 49; /* KERN_OPERATION_TIMED_OUT */
                return 0;
            }
            if (!t->semaphore_wait && ios_port_is(sem_name,IOS_SEMAPHORE) && !ios_ports[(sem_name>>8)-1].semaphore_count &&
                !ios_ports[(sem_name>>8)-1].semaphore_destroyed) {
                if ((uint32_t)regs[2] >= 1000000000) { regs[0] = 4; return 0; }
                uint64_t delay = (uint32_t)regs[1] * UINT64_C(1000000000) + (uint32_t)regs[2];
                if (!delay) { regs[0] = 49; return 0; }
                t->ulock_deadline = ios_clock_ns(CLOCK_MONOTONIC) + delay;
                if (t->ulock_deadline < ios_next_ulock) ios_next_ulock = t->ulock_deadline;
            }
            ios_semaphore_wait(sem_name, regs);
            if (!t->semaphore_wait) t->ulock_deadline = 0;
            return 0;
        }
        case -61: /* thread_switch(thread, option, time): the options only shape priority and timing */
            if (regs[1] > 3) { regs[0] = 4; return 0; } /* KERN_INVALID_ARGUMENT */
            arm_exec_a64_image_yield(0);
            regs[0] = 0;
            return 0;
        case -59: case -60: /* swtch_pri and swtch return run-queue availability on resume */
            arm_exec_a64_image_yield(1);
            regs[0] = 0;
            return 0;
        case -43: { /* mach_generate_activity_id */
            static uint64_t next_activity_id = 1;
            uint32_t count = (uint32_t)regs[1];
            if (!count || count > 16) { regs[0] = 4; return 0; }
            uint64_t first = next_activity_id;
            next_activity_id += count;
            void *out = arm_exec_a64_image_pointer(regs[2], sizeof first, 2);
            if (out) memcpy(out, &first, sizeof first);
            regs[0] = out ? 0 : 14; /* copyout returns EFAULT */
            return 0;
        }
        case -27: regs[0] = ios_current_thread_port(arm_exec_a64_image_tid(), 1); return 0;
        case -28: regs[0] = ios_port_acquire(IOS_TASK); return 0;
        case -25:
            regs[0] = ios_port_destruct(regs[0], regs[1], (int32_t)regs[2], regs[3]);
            return 0;
        case -24: {
            if (!ios_port_is(regs[0], IOS_TASK)) { regs[0] = 4; return 0; }
            const uint8_t *options = arm_exec_a64_image_pointer(regs[1], 8, 1);
            void *out = arm_exec_a64_image_pointer(regs[3], 4, 2);
            if (!options || !out) { regs[0] = 1; return 0; }
            uint32_t name;
            int code = ios_port_construct(read_le32(options), read_le32(options+4), regs[2], &name);
            if (code < 0) break;
            if (!code) memcpy(out, &name, 4);
            regs[0] = code;
            return 0;
        }
        case -72: { /* mach_voucher_extract_attr_recipe_trap */
            uint32_t *size = arm_exec_a64_image_pointer(regs[3],4,3);
            if (!size) { regs[0] = 10; return 0; }
            uint32_t capacity = read_le32((const uint8_t *)size);
            if (capacity > 5120) { regs[0] = (uint32_t)-307; return 0; }
            if (!ios_is_voucher(regs[0])) { regs[0] = 0x10000003; return 0; }
            uint8_t *out = arm_exec_a64_image_pointer(regs[2],capacity,3);
            if (!out && capacity) { regs[0] = 10; return 0; }
            struct ios_port *v = &ios_ports[(regs[0]>>8)-1];
            uint32_t recipe[] = {(uint32_t)regs[1],0,0,0};
            const void *content = NULL;
            if (recipe[0] == 4 && v->voucher_priority) {
                recipe[1] = 701;
                recipe[3] = sizeof v->voucher_priority;
                content = &v->voucher_priority;
            } else if (recipe[0] == 7 && v->voucher_size) {
                recipe[1] = 211;
                recipe[3] = v->voucher_size;
                content = v->voucher_data;
            } else if (recipe[0] == 3 && (v->voucher_bank || v->kind == IOS_DEFAULT_BANK_VOUCHER)) break;
            /* XNU copies out the unchanged capacity on an undersized recipe. */
            uint32_t length = 0;
            if (content && capacity >= sizeof recipe+recipe[3]) {
                memcpy(out,recipe,sizeof recipe);
                memcpy(out+sizeof recipe,content,recipe[3]);
                length = sizeof recipe+recipe[3];
            } else if (content) length = capacity;
            memcpy(size,&length,4);
            regs[0] = 0;
            return 0;
        }
        case -70: { /* host_create_mach_voucher_trap, BANK_CREATE */
            if (!ios_port_is(regs[0], IOS_HOST)) { regs[0] = 4; return 0; }
            if (regs[2] > 5120) { regs[0] = (uint32_t)-307; return 0; }
            const uint8_t *recipe = arm_exec_a64_image_pointer(regs[1], regs[2], 1);
            void *out = arm_exec_a64_image_pointer(regs[3], 4, 2);
            if ((!recipe && regs[2]) || !out) { regs[0] = 10; return 0; }
            uint32_t name;
            int result = ios_create_voucher(recipe, regs[2], &name);
            if (result < 0) break;
            if (!result) memcpy(out, &name, 4);
            regs[0] = result;
            return 0;
        }
        case -29: regs[0] = ios_port_acquire(IOS_HOST); return 0;
        case 1: return 1; /* exit */
        case 520: case 521: { /* terminate_with_payload, abort_with_payload: the process ends, with the reason */
            const uint8_t *text = regs[16] == 521 && regs[4] ? arm_exec_a64_image_pointer(regs[4], 1, 1) : NULL;
            fprintf(stderr, "[ios] %s: %s namespace=%llu code=%#llx%s%.200s\n", ios_proc_comm,
                    regs[16] == 521 ? "abort" : "terminate", (unsigned long long)regs[0],
                    (unsigned long long)regs[1], text ? " reason: " : "", text ? (const char *)text : "");
            return 1;
        }
        case 33: {
            char path[1024];
            int error = ios_path64(regs[0], path);
            return ios_bsd_result64(regs, flags, error ? error : ios_file_access(path, regs[1], 1));
        }
        case 199: { /* lseek */
            uint64_t slot = regs[0];
            if (slot >= ios_nofile_default || !ios_fds[slot]) return ios_bsd_result64(regs, flags, -9);
            if (regs[2] > 2) return ios_bsd_result64(regs, flags, -22);
            off_t offset = lseek(ios_fds[slot]-1, (off_t)regs[1], regs[2]);
            return ios_bsd_result64(regs, flags, offset < 0 ? -errno : offset);
        }
        case 97:
#ifdef __linux__
            if (regs[0] == 32) return ios_bsd_result64(regs, flags, ios_netsrc_socket(regs[1], regs[2]));
            if (regs[0] == 2 || regs[0] == 30) return ios_bsd_result64(regs, flags, ios_inet_socket(regs[0], regs[1], regs[2]));
#endif
            if (regs[0] != 1) break;
            return ios_bsd_result64(regs, flags, ios_local_socket(regs[1], regs[2]));
#ifdef __linux__
        case 447: return ios_bsd_result64(regs, flags, ios_connectx64(regs));
        case 98: case 409: { /* connect, connect_nocancel */
            if (regs[2] < 3 || regs[2] > 106) return ios_bsd_result64(regs, flags, -22);
            const uint8_t *address = arm_exec_a64_image_pointer(regs[1], regs[2], 1);
            if (!address) return ios_bsd_result64(regs, flags, -14);
            if (address[1] == 1) return ios_bsd_result64(regs, flags, ios_local_connect(regs[0], address, regs[2]));
            if (address[1] == 32) /* sockaddr_ctl: only the netsrc control exists */
                return ios_bsd_result64(regs, flags, (uint32_t)regs[0] < ios_nofile_default && ios_netsrc_peer[(uint32_t)regs[0]] && read_le32(address+4) == IOS_NETSRC_CTL_ID ? 0 : -61);
            int fd = ios_host_fd(regs[0]);
            struct sockaddr_storage host;
            socklen_t host_len;
            int error = fd < 0 ? -9 : ios_sockaddr_host(address, regs[2], &host, &host_len);
            if (!error && connect(fd, (struct sockaddr *)&host, host_len) < 0) error = -ios_errno(errno);
            if (getenv("LUNARIA_TRACE_NET") && address[1] != 1) {
                char text[64] = "?";
                if (address[1] == 2) inet_ntop(AF_INET, address+4, text, sizeof text);
                else inet_ntop(AF_INET6, address+8, text, sizeof text);
                fprintf(stderr, "[net] connect %s:%u -> %d\n", text, address[2] << 8 | address[3], error);
            }
            return ios_bsd_result64(regs, flags, error);
        }
        case 104: case 106: { /* bind, listen */
            int fd = ios_host_fd(regs[0]);
            if (fd < 0) return ios_bsd_result64(regs, flags, -9);
            if (regs[16] == 106) return ios_bsd_result64(regs, flags, listen(fd, (int)regs[1]) ? -ios_errno(errno) : 0);
            const uint8_t *address = arm_exec_a64_image_pointer(regs[1], regs[2] ? regs[2] : 1, 1);
            struct sockaddr_storage host;
            socklen_t host_len;
            int error = !address ? -14 : ios_sockaddr_host(address, regs[2], &host, &host_len);
            if (!error && bind(fd, (struct sockaddr *)&host, host_len) < 0) error = -ios_errno(errno);
            return ios_bsd_result64(regs, flags, error);
        }
        case 30: case 404: { /* accept, accept_nocancel */
            int fd = ios_host_fd(regs[0]);
            if (fd < 0) return ios_bsd_result64(regs, flags, -9);
            struct sockaddr_storage host;
            socklen_t host_len = sizeof host;
            int connection = accept4(fd, (struct sockaddr *)&host, &host_len, SOCK_CLOEXEC);
            if (connection < 0) return ios_bsd_result64(regs, flags, -ios_errno(errno));
            int slot = ios_install_fd(connection, 0);
            if (slot >= 0) { int error = ios_return_address(regs[1], regs[2], (struct sockaddr *)&host); if (error) { ios_fds[slot] = 0; close(connection); slot = error; } }
            return ios_bsd_result64(regs, flags, slot);
        }
        case 31: case 32: { /* getpeername, getsockname */
            int fd = ios_host_fd(regs[0]);
            if (fd < 0) return ios_bsd_result64(regs, flags, -9);
            struct sockaddr_storage host;
            socklen_t host_len = sizeof host;
            int rc = regs[16] == 31 ? getpeername(fd, (struct sockaddr *)&host, &host_len) : getsockname(fd, (struct sockaddr *)&host, &host_len);
            int error = rc ? -ios_errno(errno) : ios_return_address(regs[1], regs[2], (struct sockaddr *)&host);
            return ios_bsd_result64(regs, flags, error);
        }
        case 133: case 413: case 29: case 403: { /* sendto, sendto_nocancel, recvfrom, recvfrom_nocancel */
            if ((regs[16] == 133 || regs[16] == 413) && (uint32_t)regs[0] < ios_nofile_default && ios_netsrc_peer[(uint32_t)regs[0]]) {
                const uint8_t *request = arm_exec_a64_image_pointer(regs[1], regs[2], 1);
                return ios_bsd_result64(regs, flags, request ? ios_netsrc_request((uint32_t)regs[0], request, regs[2]) : -14);
            }
            int64_t result = ios_net_transfer(regs, regs[16] == 133 || regs[16] == 413, 0);
            if (trace) fprintf(stderr, "[net] %s fd=%llu len=%llu -> %lld\n", regs[16] == 133 || regs[16] == 413 ? "sendto" : "recvfrom", (unsigned long long)regs[0], (unsigned long long)regs[2], (long long)result);
            return ios_bsd_result64(regs, flags, result);
        }
        case 28: case 402: case 27: case 401: /* sendmsg, recvmsg and their nocancel forms */
            return ios_bsd_result64(regs, flags, ios_net_transfer(regs, regs[16] == 28 || regs[16] == 402, 1));
        case 135: { /* socketpair */
            if (regs[0] != 1 || (regs[1] != 1 && regs[1] != 2 && regs[1] != 5)) return ios_bsd_result64(regs, flags, -43);
            uint8_t *out = arm_exec_a64_image_pointer(regs[3], 8, 2);
            if (!out) return ios_bsd_result64(regs, flags, -14);
            int pair[2];
            int type = regs[1] == 1 ? SOCK_STREAM : regs[1] == 2 ? SOCK_DGRAM : SOCK_SEQPACKET;
            if (socketpair(AF_UNIX, type | SOCK_CLOEXEC, 0, pair)) return ios_bsd_result64(regs, flags, -ios_errno(errno));
            int a = ios_install_fd(pair[0], 0), b = a < 0 ? a : ios_install_fd(pair[1], 0);
            if (a < 0 || b < 0) { if (a >= 0) { ios_fds[a] = 0; close(pair[0]); } return ios_bsd_result64(regs, flags, a < 0 ? a : b); }
            uint32_t slots[2] = {(uint32_t)a, (uint32_t)b};
            memcpy(out, slots, 8);
            return ios_bsd_result64(regs, flags, 0);
        }
        case 105: return ios_bsd_result64(regs, flags, ios_net_setsockopt(regs[0], (int)regs[1], (int)regs[2], regs[3], regs[4]));
        case 118: return ios_bsd_result64(regs, flags, ios_net_getsockopt(regs[0], (int)regs[1], (int)regs[2], regs[3], regs[4]));
        case 134: { /* shutdown */
            int fd = ios_host_fd(regs[0]);
            if (fd < 0) return ios_bsd_result64(regs, flags, -9);
            return ios_bsd_result64(regs, flags, shutdown(fd, (int)regs[1]) ? -ios_errno(errno) : 0);
        }
        case 93: case 407: {
            int64_t result = ios_net_select((uint32_t)regs[0], regs[1], regs[2], regs[3], regs[4]);
            if (trace) fprintf(stderr, "[net] select nfds=%llu -> %lld\n", (unsigned long long)regs[0], (long long)result);
            return ios_bsd_result64(regs, flags, result);
        }
        case 230: case 417: return ios_bsd_result64(regs, flags, ios_net_poll(regs[0], (uint32_t)regs[1], (int)regs[2]));
#endif
        case 92: case 406: { /* fcntl and fcntl_nocancel take int fd and int cmd. */
            uint32_t fd = (uint32_t)regs[0];
            uint32_t cmd = (uint32_t)regs[1];
            if (fd >= ios_nofile_default || !ios_fds[fd]) return ios_bsd_result64(regs, flags, -9);
            switch (cmd) {
            case 1: return ios_bsd_result64(regs, flags, ios_fd_cloexec[fd]);
            case 2:
                if (ios_fd_guards[fd].id && !(regs[2] & 1)) return ios_fd_guard_violation(fd, "clear cloexec");
                ios_fd_cloexec[fd] = regs[2] & 1;
                return ios_bsd_result64(regs, flags, 0);
#ifdef __linux__
            case 50: { /* F_GETPATH */
                char path[1024];
                int result = ios_fd_guest_path64(ios_fds[fd]-1, path);
                if (result) return ios_bsd_result64(regs, flags, result);
                size_t len = strlen(path)+1;
                void *out = arm_exec_a64_image_pointer(regs[2], len, 2);
                if (!out) return ios_bsd_result64(regs, flags, -14);
                memcpy(out, path, len);
                return ios_bsd_result64(regs, flags, 0);
            }
#endif
            case 3: { /* F_GETFL */
                int mode = fcntl(ios_fds[fd]-1, F_GETFL);
                if (mode < 0) return ios_bsd_result64(regs, flags, -ios_errno(errno));
                int out = (mode & O_ACCMODE) | (mode & O_NONBLOCK ? 4 : 0) | (mode & O_APPEND ? 8 : 0);
                return ios_bsd_result64(regs, flags, out);
            }
            case 4: { /* F_SETFL */
                int host = ios_fds[fd]-1, mode = fcntl(host, F_GETFL);
                if (mode < 0) return ios_bsd_result64(regs, flags, -ios_errno(errno));
                mode = (mode & ~(O_NONBLOCK | O_APPEND)) | (regs[2] & 4 ? O_NONBLOCK : 0) | (regs[2] & 8 ? O_APPEND : 0);
                return ios_bsd_result64(regs, flags, fcntl(host, F_SETFL, mode) ? -ios_errno(errno) : 0);
            }
            case 90: case 91: case 92: case 93: { /* Darwin open-file-description locks */
                uint8_t *lock = arm_exec_a64_image_pointer(regs[2], cmd == 93 ? 40 : 24, cmd == 92 ? 3 : 1);
                if (!lock) return ios_bsd_result64(regs, flags, -14);
                static const short to_host[4] = {-1, F_RDLCK, F_UNLCK, F_WRLCK};
                uint16_t type = read_le32(lock+20) & 0xffff, whence = read_le32(lock+20) >> 16;
                if (type < 1 || type > 3) return ios_bsd_result64(regs, flags, -22);
                struct flock host = {0};
                host.l_type = to_host[type];
                host.l_whence = whence;
                memcpy(&host.l_start, lock, 8);
                memcpy(&host.l_len, lock+8, 8);
                if (cmd == 93) {
                    uint64_t sec = read_le64(lock+24), ns = read_le64(lock+32);
                    if ((int64_t)sec < 0 || ns >= 1000000000) return ios_bsd_result64(regs,flags,-22);
                    uint32_t thread = ios_current_thread_port(arm_exec_a64_image_tid(),0);
                    if (!thread) return ios_bsd_result64(regs,flags,-12);
                    struct ios_port *t = &ios_ports[(thread>>8)-1];
                    int rc = fcntl(ios_fds[fd]-1,F_OFD_SETLK,&host);
                    int error = rc ? ios_errno(errno) : 0;
                    if (error && trace) fprintf(stderr,"[ios] timed OFD lock fd=%u type=%u start=%lld failed: %d\n",
                                                (unsigned)fd,type,(long long)host.l_start,error);
                    uint64_t now = ios_clock_ns(CLOCK_MONOTONIC);
                    if (error == 35 || error == 13) {
                        if (!t->ofd_deadline) t->ofd_deadline = sec > (UINT64_MAX-now-ns)/1000000000 ?
                            UINT64_MAX : now + sec*1000000000 + ns;
                        if (now < t->ofd_deadline) {
                            t->ulock_deadline = now + (t->ofd_deadline-now < 1000000 ? t->ofd_deadline-now : 1000000);
                            if (t->ulock_deadline < ios_next_ulock) ios_next_ulock = t->ulock_deadline;
                            arm_exec_a64_image_wait_port(thread ^ 1u);
                            return 0;
                        }
                        error = 35;
                    }
                    t->ofd_deadline = t->ulock_deadline = 0;
                    t->ulock_woken = t->ulock_timed_out = 0;
                    return ios_bsd_result64(regs,flags,-error);
                }
                int command = cmd == 90 ? F_OFD_SETLK : cmd == 91 ? F_OFD_SETLKW : F_OFD_GETLK;
                if (fcntl(ios_fds[fd]-1, command, &host)) {
                    int error = ios_errno(errno);
                    if (trace) fprintf(stderr,"[ios] OFD lock cmd=%u fd=%u type=%u start=%lld failed: %d\n",
                                       (unsigned)cmd,(unsigned)fd,type,(long long)host.l_start,error);
                    return ios_bsd_result64(regs,flags,-error);
                }
                if (cmd == 92) {
                    type = host.l_type == F_RDLCK ? 1 : host.l_type == F_WRLCK ? 3 : 2;
                    memcpy(lock, &host.l_start, 8);
                    memcpy(lock+8, &host.l_len, 8);
                    uint32_t packed = type | (uint32_t)host.l_whence << 16;
                    memcpy(lock+20, &packed, 4);
                }
                return ios_bsd_result64(regs, flags, 0);
            }
#ifdef __linux__
            case 63: { /* F_GETPROTECTIONCLASS */
                uint32_t value;
                ssize_t n = fgetxattr(ios_fds[fd]-1, "user.lunaria.protection-class", &value, sizeof value);
                if (n < 0 && (errno == ENODATA || errno == ENOTSUP)) return ios_bsd_result64(regs, flags, 3);
                if (n != sizeof value) return ios_bsd_result64(regs, flags, n < 0 ? -ios_errno(errno) : -5);
                return ios_bsd_result64(regs, flags, value);
            }
            case 64: { /* F_SETPROTECTIONCLASS */
                uint32_t value = regs[2];
                if (!value || value > 6) return ios_bsd_result64(regs, flags, -22);
                if (!ios_fd_data_volume[fd]) return ios_bsd_result64(regs, flags, -30);
                int rc = fsetxattr(ios_fds[fd]-1, "user.lunaria.protection-class", &value, sizeof value, 0);
                return ios_bsd_result64(regs, flags, rc ? -ios_errno(errno) : 0);
            }
#else
            case 63: return ios_bsd_result64(regs, flags, 3);
            case 64: return ios_bsd_result64(regs, flags, 0);
#endif
            case 95: /* F_SETCONFINED */
            case 44: /* F_RDADVISE: a read-ahead hint */
            case 45: /* F_RDAHEAD */
            case 48: /* F_NOCACHE */
                return ios_bsd_result64(regs, flags, 0);
            case 96: /* F_GETCONFINED */
                return ios_bsd_result64(regs, flags, 0);
            case 97: /* Unsigned host images have no registered signature coverage. */
                return ios_bsd_result64(regs, flags, -45); /* ENOTSUP: no host signature registrar */
            case 98: /* F_CHECK_LV: host-loaded processes do not require library validation. */
                return ios_bsd_result64(regs, flags, 0);
            }
            break;
        }
        case 65: case 405: { /* msync / msync_nocancel */
            unsigned options = regs[2];
            if ((regs[0] & 16383) || !regs[1] || regs[1] > UINT64_MAX-16383 ||
                (options & 17) == 17) return ios_bsd_result64(regs,flags,-22);
            if (options & 12) break; /* VM_SYNC_KILLPAGES / VM_SYNC_DEACTIVATE */
            size_t length = (regs[1]+16383) & ~UINT64_C(16383);
            void *mapped = arm_exec_a64_image_pointer(regs[0],length,0);
            if (!mapped) return ios_bsd_result64(regs,flags,-12);
            int host_flags = options & 1 ? MS_ASYNC : MS_SYNC;
            if (options & 2) host_flags |= MS_INVALIDATE;
            return ios_bsd_result64(regs,flags,msync(mapped,length,host_flags) ? -errno : 0);
        }
        case 75: {
            static const int advice[] = {MADV_NORMAL, MADV_RANDOM, MADV_SEQUENTIAL,
                                         MADV_WILLNEED, MADV_COLD, MADV_FREE};
            if (regs[2] >= sizeof advice / sizeof *advice && regs[2] != 7 && regs[2] != 8) break;
            if ((regs[0] & 16383) || regs[1] > UINT64_MAX-16383)
                return ios_bsd_result64(regs, flags, -22);
            size_t n = (regs[1]+16383) & ~UINT64_C(16383);
            if (!n) return ios_bsd_result64(regs, flags, 0);
            void *pages = arm_exec_a64_image_pointer(regs[0], n, 0);
            if (!pages) return ios_bsd_result64(regs, flags, -12);
            /* Darwin DONTNEED deactivates pages without discarding their contents.
             * Linux MADV_DONTNEED would destroy private dirty or anonymous pages. */
            /* Reclaim reusable pages immediately so reuse has no pending lazy discard. */
            if (regs[2] == 8) return ios_bsd_result64(regs, flags, 0);
            int hint = regs[2] == 7 ? MADV_DONTNEED : advice[regs[2]];
            return ios_bsd_result64(regs, flags, madvise(pages, n, hint) ? -errno : 0);
        }
        case 117: { /* getrusage */
            int who = (int32_t)regs[0];
            if (who != 0 && who != -1) return ios_bsd_result64(regs,flags,-22);
            struct rusage usage = {0};
            if (who == 0 && getrusage(RUSAGE_SELF,&usage)) return ios_bsd_result64(regs,flags,-errno);
            /* The guest has no child processes. Darwin reports peak RSS in bytes. */
            int64_t rss = usage.ru_maxrss;
#ifdef __linux__
            rss *= 1024;
#endif
            int64_t values[] = {usage.ru_utime.tv_sec,usage.ru_utime.tv_usec,
                                usage.ru_stime.tv_sec,usage.ru_stime.tv_usec,
                                rss,usage.ru_ixrss,usage.ru_idrss,usage.ru_isrss,
                                usage.ru_minflt,usage.ru_majflt,usage.ru_nswap,
                                usage.ru_inblock,usage.ru_oublock,usage.ru_msgsnd,usage.ru_msgrcv,
                                usage.ru_nsignals,usage.ru_nvcsw,usage.ru_nivcsw};
            void *out = arm_exec_a64_image_pointer(regs[1],sizeof values,2);
            if (!out) return ios_bsd_result64(regs,flags,-14);
            memcpy(out,values,sizeof values);
            return ios_bsd_result64(regs,flags,0);
        }
        case 116: {
            void *tv = arm_exec_a64_image_pointer(regs[0], 16, 2);
            void *tz = arm_exec_a64_image_pointer(regs[1], 8, 2);
            void *absolute = arm_exec_a64_image_pointer(regs[2], 8, 2);
            if ((regs[0] && !tv) || (regs[1] && !tz) || (regs[2] && !absolute))
                return ios_bsd_result64(regs, flags, -14);
            struct timespec now;
            if (tv) {
                if (clock_gettime(CLOCK_REALTIME, &now)) return ios_bsd_result64(regs, flags, -errno);
                uint64_t timeval[2] = {now.tv_sec, now.tv_nsec / 1000};
                memcpy(tv, timeval, sizeof timeval);
            }
            if (tz) memset(tz, 0, 8);
            if (absolute) {
                if (clock_gettime(CLOCK_MONOTONIC, &now)) return ios_bsd_result64(regs, flags, -errno);
                uint64_t ticks = (uint64_t)now.tv_sec * 1000000000 + now.tv_nsec;
                memcpy(absolute, &ticks, sizeof ticks);
            }
            return ios_bsd_result64(regs, flags, 0);
        }
        case 274: case 202: {
            uint32_t named_mib[2];
            const uint8_t *mib;
            uint64_t mib_count = regs[1];
            if (regs[16] == 274) {
                static const struct { const char *name; uint32_t group, number; } names[] = {
                    {"hw.machine",6,1}, {"hw.model",6,2}, {"hw.pagesize",6,7},
                    {"hw.ncpu",6,3}, {"hw.memsize",6,24}, {"kern.osversion",1,65},
                    {"kern.usrstack64",1,59}, {"kern.boottime",1,21},
                    {"hw.physmem",6,5}, {"kern.maxfilesperproc",1,29},
                    {"kern.ostype",1,1}, {"kern.osrelease",1,2}, {"kern.version",1,4}, {"kern.hostname",1,10}
                };
                if (!regs[1] || regs[1] >= 1024) return ios_bsd_result64(regs, flags, -22);
                const char *name = arm_exec_a64_image_pointer(regs[0], regs[1], 1);
                if (!name) return ios_bsd_result64(regs, flags, -14);
#ifdef __linux__
                static const char sentinel_name[] = "security.mac.sandbox.sentinel";
                if (regs[1] == sizeof sentinel_name-1 && !memcmp(name, sentinel_name, sizeof sentinel_name-1)) {
                    /* _amkrtemp appends the boot-wide sentinel to the target path.
                     * All guest processes must see the same eight-character suffix. */
                    char sentinel[] = ".sb-XXXXXXXX";
                    int fd = open("/proc/sys/kernel/random/boot_id", O_RDONLY | O_CLOEXEC);
                    if (fd < 0) return ios_bsd_result64(regs, flags, -ios_errno(errno));
                    ssize_t n;
                    do n = read(fd, sentinel+4, 8); while (n < 0 && errno == EINTR);
                    close(fd);
                    return ios_bsd_result64(regs, flags, n == 8 ?
                        ios_sysctl_read64(regs, sentinel, sizeof sentinel) : -5);
                }
#endif
                size_t index = 0;
                while (index < sizeof names/sizeof *names &&
                       (strlen(names[index].name) != regs[1] || memcmp(names[index].name,name,regs[1])))
                    index++;
                if (index == sizeof names/sizeof *names) return ios_bsd_result64(regs, flags, -2);
                named_mib[0] = names[index].group;
                named_mib[1] = names[index].number;
                mib = (const uint8_t *)named_mib;
                mib_count = 2;
            } else {
                if (!mib_count || mib_count > 24) return ios_bsd_result64(regs, flags, -22);
                mib = arm_exec_a64_image_pointer(regs[0], mib_count*4, 1);
                if (!mib) return ios_bsd_result64(regs, flags, -14);
            }
            if (trace && mib_count >= 2) fprintf(stderr, "[ios] sysctl %u.%u\n",
                                               read_le32(mib), read_le32(mib+4));
            int proc_pid = mib_count == 4 && read_le32(mib) == 1 &&
                           read_le32(mib+4) == 14 && read_le32(mib+8) == 1;
            /* NET_RT_IFLIST: the routing socket's interface and address list behind getifaddrs. */
            int iflist = mib_count == 6 && read_le32(mib) == 4 && read_le32(mib+4) == 17 &&
                         !read_le32(mib+8) && !read_le32(mib+12) && read_le32(mib+16) == 3;
            if (!proc_pid && !iflist && mib_count != 2) break;
            uint64_t value, boot_timeval[2];
            const void *data = &value;
            plist_t doc = NULL;
            size_t size;
            uint32_t proc[648 / 4];
            uint8_t iflist_data[184] = {0};
            if (iflist) {
                /* Only the loopback interface lo0: one RTM_IFINFO with its link-level name, and one
                 * RTM_NEWADDR carrying 255.0.0.0 and 127.0.0.1. */
                uint8_t *m = iflist_data;
                m[0] = 132; m[2] = 5; m[3] = 0xe;                   /* if_msghdr: len, version, RTM_IFINFO */
                m[4] = 0x10;                                        /* ifm_addrs = RTA_IFP */
                m[8] = 0x49; m[9] = 0x80;                           /* UP | LOOPBACK | RUNNING | MULTICAST */
                m[12] = 1;                                          /* ifm_index */
                m[16] = 24; m[17] = 0; m[19] = 6;                   /* if_data: IFT_LOOP, hdrlen */
                m[24] = 0; m[25] = 0x40;                            /* ifi_mtu = 16384 */
                uint8_t *sdl = iflist_data + 112;
                sdl[0] = 20; sdl[1] = 18; sdl[2] = 1; sdl[4] = 24;  /* sockaddr_dl: AF_LINK, index 1, IFT_LOOP */
                sdl[5] = 3; memcpy(sdl+8, "lo0", 3);
                uint8_t *ifa = iflist_data + 132;
                ifa[0] = 52; ifa[2] = 5; ifa[3] = 0xc;              /* ifa_msghdr: RTM_NEWADDR */
                ifa[4] = 0x24;                                      /* RTA_NETMASK | RTA_IFA */
                ifa[12] = 1;                                        /* ifam_index */
                uint8_t *mask = ifa + 20, *addr = ifa + 36;
                mask[0] = addr[0] = 16; mask[1] = addr[1] = 2;      /* sockaddr_in, AF_INET */
                mask[4] = 255;
                addr[4] = 127; addr[7] = 1;
                data = iflist_data; size = sizeof iflist_data;
            } else if (proc_pid) {
                /* Darwin LP64 kinfo_proc, including the embedded eproc. */
                uint32_t pid = (uint32_t)getpid();
                memset(proc, 0, sizeof proc);
                proc[36/4] = 2; /* SRUN */
                proc[40/4] = pid;
                const uint64_t stack = UINT64_C(0x170000000);
                memcpy((uint8_t *)proc+56, &stack, sizeof stack);
                memcpy((uint8_t *)proc+243, ios_proc_comm, sizeof ios_proc_comm);
                proc[392/4] = proc[396/4] = ios_uid;
                proc[400/4] = proc[404/4] = ios_gid;
                proc[420/4] = ios_uid;
                proc[424/4] = 1;
                proc[428/4] = ios_gid;
                proc[560/4] = 1;
                proc[564/4] = pid;
                proc[572/4] = UINT32_MAX;
                data = proc;
                size = read_le32(mib+12) == pid ? sizeof proc : 0;
            } else if (read_le32(mib) == 6 && read_le32(mib+4) == 1) {
                data = "iPhone6,1"; size = sizeof "iPhone6,1";
            } else if (read_le32(mib) == 6 && read_le32(mib+4) == 2) {
                data = "N51AP"; size = sizeof "N51AP";
            } else if (read_le32(mib) == 6 && read_le32(mib+4) == 3) {
                value = 2; size = 4;
            } else if (read_le32(mib) == 1 && read_le32(mib+4) == 29) {
                value = ios_nofile_default; size = 4;
            } else if (read_le32(mib) == 6 && read_le32(mib+4) == 5) {
                value = ios_a7_memory_size; size = 4;
            } else if (read_le32(mib) == 6 && read_le32(mib+4) == 24) {
                value = ios_a7_memory_size; size = 8;
            } else if (read_le32(mib) == 6 && read_le32(mib+4) == 7) {
                value = 16384; size = 4; /* HW_PAGESIZE */
            } else if (read_le32(mib) == 1 && read_le32(mib+4) == 1) {
                data = "Darwin"; size = sizeof "Darwin";
            } else if (read_le32(mib) == 1 && read_le32(mib+4) == 2) {
                data = "16.7.0"; size = sizeof "16.7.0";
            } else if (read_le32(mib) == 1 && read_le32(mib+4) == 4) {
                static const char version[] = "Darwin Kernel Version 16.7.0: Thu Jun 15 18:33:35 PDT 2017; root:xnu-3789.70.16~4/RELEASE_ARM64_S5L8960X";
                data = version; size = sizeof version;
            } else if (read_le32(mib) == 1 && read_le32(mib+4) == 10) {
                data = "iPhone"; size = sizeof "iPhone";
            } else if (read_le32(mib) == 1 && read_le32(mib+4) == 21) {
                uint64_t wall = ios_clock_ns(CLOCK_REALTIME);
#ifdef CLOCK_BOOTTIME
                uint64_t uptime = ios_clock_ns(CLOCK_BOOTTIME);
#else
                uint64_t uptime = ios_clock_ns(CLOCK_MONOTONIC);
#endif
                uint64_t boot = wall-uptime;
                boot_timeval[0] = boot / 1000000000;
                boot_timeval[1] = boot % 1000000000 / 1000;
                data = boot_timeval; size = sizeof boot_timeval;
            } else if (read_le32(mib) == 1 && read_le32(mib+4) == 59) {
                value = UINT64_C(0x170000000); size = 8; /* KERN_USRSTACK64 */
            } else if (read_le32(mib) == 1 && read_le32(mib+4) == 65) {
                doc = ios_system_version();
                data = plist_get_string_ptr(plist_dict_get_item(doc, "ProductBuildVersion"), NULL);
                if (!data) { plist_free(doc); return ios_bsd_result64(regs, flags, -2); }
                size = strlen(data)+1;
            } else break;
            int error = ios_sysctl_read64(regs, data, size);
            plist_free(doc);
            return ios_bsd_result64(regs, flags, error);
        }
        case 494: /* persona: these processes have no adopted persona. */
            if ((uint32_t)regs[0] == 3) return ios_bsd_result64(regs, flags, -ESRCH); /* PERSONA_OP_GET */
            break;
        case 489: /* mremap_encrypted, zero cryptid needs no pager */
            if (regs[0] & 16383) return ios_bsd_result64(regs, flags, -22);
            if (!regs[2]) return ios_bsd_result64(regs, flags, 0);
            return ios_bsd_result64(regs, flags, regs[2] == 1 || regs[2] == 0x10 ? -45 : -22);
#ifdef __linux__
        case 266: {
            char name[1024];
            int error = ios_path64(regs[0], name);
            return ios_bsd_result64(regs, flags, error ? error : ios_notify_shm_open(name, regs[1]));
        }
#endif
        case 111: case 410: { /* sigsuspend / sigsuspend_nocancel */
            uint32_t name = ios_current_thread_port(arm_exec_a64_image_tid(),0);
            if (!name) return ios_bsd_result64(regs,flags,-12);
            struct ios_port *t = &ios_ports[(name>>8)-1];
            if (regs[16] == 111 && t->cancel_pending && !t->cancellation_disabled) {
                if (t->signal_suspended) t->signal_mask = t->saved_signal_mask;
                t->signal_suspended = t->cancelable_wait = 0;
                return ios_bsd_result64(regs,flags,-4);
            }
            if (!t->signal_suspended) {
                t->saved_signal_mask = t->signal_mask;
                t->signal_mask = (uint32_t)regs[0] & ~((1u << 8) | (1u << 16));
                t->signal_suspended = 1;
                t->cancelable_wait = regs[16] == 111;
            }
            arm_exec_a64_image_wait_port(name ^ 1u);
            return 0;
        }
        case 46: { /* Darwin sigaction: copyin includes the libSystem trampoline. */
            unsigned sig = regs[0];
            if (!sig || sig >= 32 || sig == 9 || sig == 17)
                return ios_bsd_result64(regs, flags, -22);
            uint32_t bit = 1u << (sig-1);
            struct ios_sigaction64 next;
            if (regs[1]) {
                const void *in = arm_exec_a64_image_pointer(regs[1], sizeof next, 1);
                if (!in) return ios_bsd_result64(regs, flags, -14);
                memcpy(&next, in, sizeof next);
                next.mask &= ~((1u << 8) | (1u << 16));
                next.flags &= sig == 20 ? 0x7fu : 0x57u;
            }
            if (regs[2]) {
                const struct ios_sigaction64 *old = &ios_sigactions[sig];
                struct { uint64_t handler; uint32_t mask, flags; } previous =
                    {old->handler, old->mask, ios_sigactions_set & bit ? old->flags & ~4u : 2u};
                void *out = arm_exec_a64_image_pointer(regs[2], sizeof previous, 2);
                if (!out) return ios_bsd_result64(regs, flags, -14);
                memcpy(out, &previous, sizeof previous);
            }
            if (regs[1]) { ios_sigactions[sig] = next; ios_sigactions_set |= bit; }
            return ios_bsd_result64(regs, flags, 0);
        }
        case 197: { /* mmap */
            uint64_t size = regs[1], off = regs[5], slot = regs[4];
            /* iOS 10 kern_mman examines individual flags. Unknown bits and
             * the historical advisory flags do not change the mapping. */
            unsigned prot = regs[2], options = (unsigned)regs[3] & 0x7c13u;
            if (!size || size > UINT64_MAX-16383 || (off & 16383) ||
                (prot & ~7u) || ((options & 0x10) && (regs[0] & 16383)))
                return ios_bsd_result64(regs, flags, -22);
            /* Anonymous pages have no file data in the vnode cache. */
            if ((options & ~0x0413u) == 0x1000 && ((options & 3) == 2 || (options & 3) == 1)) {
                uint32_t vm_flags = (uint32_t)slot;
                if (vm_flags == UINT32_MAX) vm_flags = 0;
                if (vm_flags & 0xffffffu) return ios_bsd_result64(regs, flags, -22);
                uint64_t address = regs[0];
                if (options & (0x10 | 1)) {
                    size = (size+16383) & ~UINT64_C(16383);
                    address = arm_exec_a64_image_mmap(address, size, prot, options & 1,
                                                           options & 0x10, -1, 0);
                    if (address && (options & 0x10)) ios_forget_purgeable(address, size);
                    return ios_bsd_result64(regs, flags, address ? (int64_t)address : -12);
                }
                uint32_t result = ios_vm_allocate64(&address, size, 0, vm_flags | 1u, prot);
                return ios_bsd_result64(regs, flags, result ? -12 : (int64_t)address);
            }
            if ((options & ~0x13u) || ((options & 3) != 1 && (options & 3) != 2)) break;
            if (slot >= ios_nofile_default || !ios_fds[slot]) return ios_bsd_result64(regs, flags, -9);
            size = (size+16383) & ~UINT64_C(16383);
            uint64_t addr = arm_exec_a64_image_mmap(regs[0], size, prot, options & 1,
                                                       options & 0x10, ios_fds[slot]-1, off);
            if (addr && (options & 0x10)) ios_forget_purgeable(addr, size);
            return ios_bsd_result64(regs, flags, addr ? (int64_t)addr : -(errno ? errno : 12));
        }
        case 73: { /* munmap */
            uint64_t addr = regs[0], size = regs[1];
            if (getenv("LUNARIA_TRACE_VM")) fprintf(stderr, "[ios] munmap %#llx %#llx lr=%#llx x29=%#llx\n", (unsigned long long)addr, (unsigned long long)size, (unsigned long long)regs[30], (unsigned long long)regs[29]);
            if ((addr & 16383) || !size || size > UINT64_MAX-16383 ||
                addr > UINT64_MAX - ((size+16383) & ~UINT64_C(16383)))
                return ios_bsd_result64(regs, flags, -22);
            ios_vm_unmap64(addr, (size+16383) & ~UINT64_C(16383));
            return ios_bsd_result64(regs, flags, 0);
        }
        case 194: {
            unsigned resource = regs[0] & ~UINT64_C(0x1000);
            if (resource > 9) return ios_bsd_result64(regs, flags, -22);
            /* RLIMIT_STACK is the 8 MiB the main thread was given; the others are not limited. */
            uint64_t limit[] = {resource == 8 ? ios_nofile_default : INT64_MAX, INT64_MAX};
            if (resource == 3) { limit[0] = 8u << 20; limit[1] = 64u << 20; }
            void *out = arm_exec_a64_image_pointer(regs[1], sizeof limit, 2);
            if (!out) return ios_bsd_result64(regs, flags, -14);
            memcpy(out, limit, sizeof limit);
            return ios_bsd_result64(regs, flags, 0);
        }
        case 195: { /* setrlimit: limits are not enforced, so a new one is accepted */
            if ((regs[0] & ~UINT64_C(0x1000)) > 9) return ios_bsd_result64(regs, flags, -22);
            return ios_bsd_result64(regs, flags, 0);
        }
        case 5: case 216: case 398: case 463: case 464: {
            unsigned at = regs[16] == 463 || regs[16] == 464;
            char path[1024];
            int error = ios_path64(regs[at], path);
            if (error) return ios_bsd_result64(regs, flags, error);
            if (trace) fprintf(stderr, "[ios] open %s flags=%#x\n", path, (unsigned)regs[at+1]);
#ifdef __linux__
            if (at || path[0] != '/') {
                error = ios_at_path64(at ? (int32_t)regs[0] : -2, path);
                if (error) return ios_bsd_result64(regs, flags, error);
            }
#endif
            int protected_open = regs[16] == 216;
            if (protected_open && (regs[3] & 3))
                return ios_bsd_result64(regs, flags, (regs[1] & 3) ? -22 : -45);
            int opened = ios_open_file(path, regs[at+1], 1, regs[protected_open ? 4 : at+2],
                                       protected_open ? (unsigned)regs[2] : UINT32_MAX);
            if (trace && opened < 0) fprintf(stderr, "[ios] open %s failed: %d\n", path, opened);
            return ios_bsd_result64(regs, flags, opened);
        }
#ifdef __linux__
        case IOS_METAL_SYSCALL: /* host Metal: the guest's Metal objects call the renderer */
            regs[0] = ios_metal_call(regs[0], regs[1]);
            *flags &= ~(1u << 29);
            return 0;
        case 15: { /* chmod */
            char path[1024];
            int error = ios_path64(regs[0], path);
            if (!error) error = ios_at_path64(-2, path);
            if (!error) error = ios_chmod64(path, regs[1]);
            return ios_bsd_result64(regs, flags, error);
        }
        case 128: case 465: { /* rename, renameat */
            int at = regs[16] == 465;
            char from[1024], to[1024], *source, *target;
            int error = ios_path64(regs[at],from);
            if (!error) error = ios_path64(regs[at ? 3 : 1],to);
            if (error) return ios_bsd_result64(regs,flags,error);
            int src = ios_entry_parent64(at ? (int32_t)regs[0] : -2,from,&source);
            if (src < 0) return ios_bsd_result64(regs,flags,src);
            int dst = ios_entry_parent64(at ? (int32_t)regs[2] : -2,to,&target);
            if (dst < 0) error = dst;
            else {
                if (renameat(src,source,dst,target)) error = -ios_errno(errno);
                close(dst);
            }
            close(src);
            return ios_bsd_result64(regs,flags,error);
        }
        case 10: case 137: case 472: case 136: case 475: {
            uint32_t call = regs[16];
            int at = call == 472 || call == 475;
            if (call == 472) { /* Darwin unlinkat: AT_REMOVEDIR = 0x80 */
                if (regs[2] & ~UINT64_C(0x80)) return ios_bsd_result64(regs,flags,-22);
                call = regs[2] ? 137 : 10;
            } else if (call == 475) call = 136;
            char path[1024];
            int error = ios_path64(regs[at], path);
            if (!error) {
                if (trace) fprintf(stderr, "[ios] %s %s\n", call == 136 ? "mkdir" : call == 137 ? "rmdir" : "unlink", path);
                error = ios_data_entry64(at ? (int32_t)regs[0] : -2, path, call, regs[at+1]);
            }
            return ios_bsd_result64(regs, flags, error);
        }
        case 502:
            if (regs[1] >= 1 && regs[1] <= 4) return ios_bsd_result64(regs, flags, ios_necp_action(regs));
            if (regs[1] == 9) { /* COPY_INTERFACE: the device has one interface, en0 (Wi-Fi); indices above it end the table */
                struct {
                    char name[24];
                    uint32_t index, generation, functional_type, delegate_index, flags, mtu;
                    uint8_t ipv4_signature[20], ipv6_signature[20];
                } details = {0};
                if (!regs[2] || regs[3] != 4 || !regs[4] || regs[5] < sizeof details)
                    return ios_bsd_result64(regs, flags, -22);
                const uint8_t *wanted = arm_exec_a64_image_pointer(regs[2], 4, 1);
                if (!wanted) return ios_bsd_result64(regs, flags, -14);
                uint32_t index = read_le32(wanted);
                if (!index) return ios_bsd_result64(regs, flags, -2);
                if (index == 1) {
                    memcpy(details.name, "en0", 4);
                    details.index = index;
                    details.generation = 1;
                    details.functional_type = 3; /* IFRTYPE_FUNCTIONAL_WIFI_INFRA */
                    details.mtu = 1500;
                }
                void *out = arm_exec_a64_image_pointer(regs[4], sizeof details, 2);
                if (!out) return ios_bsd_result64(regs, flags, -14);
                memcpy(out, &details, sizeof details);
                return ios_bsd_result64(regs, flags, 0);
            }
            break;
        case 169: case 170: { /* csops, csops_audittoken */
            if (regs[1] == 0) return ios_csops_status64(regs, flags);
            if (regs[1] == 11) { /* CS_OPS_IDENTITY: an 8-byte header, then the signing identifier */
                char path[PATH_MAX], name[96];
                int error = ios_process_path(regs[0] ? (pid_t)regs[0] : getpid(),path,sizeof path);
                if (error) return ios_bsd_result64(regs,flags,error);
                const char *slash = strrchr(path,'/');
                snprintf(name,sizeof name,"%s",slash ? slash+1 : path);
                uint32_t id_length = (uint32_t)strlen(name)+1, total = 8+id_length;
                uint8_t blob[8+96] = {0xfa,0xde,0x0c,0x02};
                blob[4] = total>>24; blob[5] = total>>16; blob[6] = total>>8; blob[7] = total;
                memcpy(blob+8, name, id_length);
                if (regs[3] < 8) return ios_bsd_result64(regs,flags,-34);
                uint32_t out_length = regs[3] < total ? 8 : total;
                void *dst = arm_exec_a64_image_pointer(regs[2], out_length, 2);
                if (!dst) return ios_bsd_result64(regs,flags,-14);
                memcpy(dst, blob, out_length);
                return ios_bsd_result64(regs,flags,out_length < total ? -34 : 0);
            }
            if (regs[1] != 7) break;
            uint8_t *peer = NULL;
            if (regs[0] && (uint32_t)regs[0] != (uint32_t)getpid()) {
                peer = ios_peer_entitlements((pid_t)regs[0]);
                if (!peer && kill((pid_t)regs[0], 0)) return ios_bsd_result64(regs,flags,-3);
            }
            if (regs[3] < 8) { free(peer); return ios_bsd_result64(regs,flags,-34); }
            uint8_t header[8] = {0};
            const uint8_t *entitlements = regs[0] && (uint32_t)regs[0] != (uint32_t)getpid() ? peer : ios_entitlements;
            const uint8_t *data = entitlements ? entitlements : header;
            uint32_t length = entitlements ? read_be32(data+4) : sizeof header;
            int result = 0;
            if (regs[3] < length) {
                memcpy(header,data,sizeof header);
                data = header;
                length = sizeof header;
                result = -34;
            }
            void *out = arm_exec_a64_image_pointer(regs[2],length,2);
            if (!out) { free(peer); return ios_bsd_result64(regs,flags,-14); }
            memcpy(out,data,length);
            free(peer);
            return ios_bsd_result64(regs,flags,result);
        }
        case 501: { /* necp_open: private policy client session */
            if (regs[0] & 1) return ios_bsd_result64(regs, flags, -13);
            int fd = eventfd(0,EFD_NONBLOCK | EFD_CLOEXEC | EFD_SEMAPHORE);
            if (fd < 0) return ios_bsd_result64(regs, flags, -errno);
            int slot = ios_install_fd(fd,1);
            if (slot >= 0) ios_necp_fd[slot] = 1;
            return ios_bsd_result64(regs, flags, slot);
        }
#endif
        case 268: case 269: case 270: case 271: case 272: case 273: {
            /* POSIX named semaphores: sem_open, sem_close, sem_unlink, sem_wait, sem_trywait, sem_post.
             * The handle returned to libc is an opaque non-negative number. */
            static struct ios_sem { char name[64]; int32_t count; _Bool live; } sems[32];
            const uint32_t wait_base = 0x7e000000;
            if (regs[16] == 268 || regs[16] == 270) {
                char name[sizeof sems[0].name];
                int error = ios_string64(regs[0], name, sizeof name);
                if (error) return ios_bsd_result64(regs, flags, error);
                unsigned i = 0;
                while (i < 32 && (!sems[i].live || strcmp(sems[i].name, name))) i++;
                if (regs[16] == 270) {
                    if (i == 32) return ios_bsd_result64(regs, flags, -2);
                    sems[i].live = 0;
                    return ios_bsd_result64(regs, flags, 0);
                }
                int oflag = (int)regs[1]; /* Darwin O_CREAT 0x200, O_EXCL 0x800 */
                if (i < 32) return ios_bsd_result64(regs, flags, (oflag & 0x200) && (oflag & 0x800) ? -17 : i+1);
                if (!(oflag & 0x200)) return ios_bsd_result64(regs, flags, -2);
                for (i = 0; i < 32 && sems[i].live; i++);
                if (i == 32) return ios_bsd_result64(regs, flags, -24);
                snprintf(sems[i].name, sizeof sems[i].name, "%s", name);
                sems[i].count = (int32_t)regs[3];
                sems[i].live = 1;
                return ios_bsd_result64(regs, flags, i+1);
            }
            uint64_t handle = regs[0];
            if (!handle || handle > 32 || !sems[handle-1].live) return ios_bsd_result64(regs, flags, -9);
            struct ios_sem *sem = &sems[handle-1];
            if (regs[16] == 269) return ios_bsd_result64(regs, flags, 0);
            if (regs[16] == 273) {
                sem->count++;
                arm_exec_a64_image_wake_port(wait_base + (uint32_t)handle);
                return ios_bsd_result64(regs, flags, 0);
            }
            if (sem->count > 0) { sem->count--; return ios_bsd_result64(regs, flags, 0); }
            if (regs[16] == 272) return ios_bsd_result64(regs, flags, -35); /* EAGAIN */
            arm_exec_a64_image_wait_port(wait_base + (uint32_t)handle);
            return 0; /* retried when sem_post wakes this thread */
        }
        case 285: { /* settid(uid, gid): a thread's credentials; the guest enforces no file permissions */
            struct ios_thread_credentials { uint32_t tid, uid, gid; };
            static struct ios_thread_credentials credentials[64];
            uint32_t tid = arm_exec_a64_image_tid();
            unsigned i = 0;
            while (i < 64 && credentials[i].tid && credentials[i].tid != tid) i++;
            if (i == 64) return ios_bsd_result64(regs, flags, -12);
            credentials[i].tid = tid;
            credentials[i].uid = (uint32_t)regs[0];
            credentials[i].gid = (uint32_t)regs[1];
            return ios_bsd_result64(regs, flags, 0);
        }
        case 48: { /* sigprocmask(how, set, oldset): the process signal mask; no signal is ever delivered */
            static uint32_t mask;
            uint32_t old = mask, set = 0;
            if (regs[1]) {
                const uint32_t *in = arm_exec_a64_image_pointer(regs[1], sizeof set, 1);
                if (!in) return ios_bsd_result64(regs, flags, -14);
                set = *in & ~((1u<<8) | (1u<<16)); /* SIGKILL and SIGSTOP cannot be blocked */
                if (regs[0] == 1) mask |= set;
                else if (regs[0] == 2) mask &= ~set;
                else if (regs[0] == 3) mask = set;
                else return ios_bsd_result64(regs, flags, -22);
            }
            if (regs[2]) {
                uint32_t *out = arm_exec_a64_image_pointer(regs[2], sizeof old, 2);
                if (!out) return ios_bsd_result64(regs, flags, -14);
                *out = old;
            }
            return ios_bsd_result64(regs, flags, 0);
        }
        case 54: { /* ioctl: the file-descriptor ioctls; devices answer the rest with ENOTTY */
            uint32_t slot = regs[0], cmd = regs[1];
            if (slot >= ios_nofile_default || !ios_fds[slot]) return ios_bsd_result64(regs, flags, -9);
            int fd = ios_fds[slot]-1;
            if (cmd == 0x4004667f) { /* FIONREAD */
                int n = 0;
                int *out = arm_exec_a64_image_pointer(regs[2], sizeof n, 2);
                if (!out) return ios_bsd_result64(regs, flags, -14);
                if (ioctl(fd, FIONREAD, &n)) return ios_bsd_result64(regs, flags, -ENOTTY);
                memcpy(out, &n, sizeof n);
                return ios_bsd_result64(regs, flags, 0);
            }
            if (cmd == 0x8004667e || cmd == 0x8004667d) { /* FIONBIO / FIOASYNC */
                const int *in = arm_exec_a64_image_pointer(regs[2], sizeof *in, 1);
                if (!in) return ios_bsd_result64(regs, flags, -14);
                if (cmd == 0x8004667e) {
                    int mode = fcntl(fd, F_GETFL);
                    if (mode < 0 || fcntl(fd, F_SETFL, *in ? mode | O_NONBLOCK : mode & ~O_NONBLOCK))
                        return ios_bsd_result64(regs, flags, -errno);
                }
                return ios_bsd_result64(regs, flags, 0);
            }
            if (cmd == 0x20006601 || cmd == 0x20006602) return ios_bsd_result64(regs, flags, 0); /* FIOCLEX / FIONCLEX */
            if (cmd == 0xc0644e03 && ios_netsrc_peer[slot]) { /* CTLIOCGINFO {ctl_id, ctl_name[96]} */
                uint8_t *info = arm_exec_a64_image_pointer(regs[2], 100, 3);
                if (!info) return ios_bsd_result64(regs, flags, -14);
                if (strncmp((const char *)info+4, "com.apple.netsrc", 96)) return ios_bsd_result64(regs, flags, -2);
                uint32_t id = IOS_NETSRC_CTL_ID;
                memcpy(info, &id, 4);
                return ios_bsd_result64(regs, flags, 0);
            }
            return ios_bsd_result64(regs, flags, -25); /* ENOTTY */
        }
        case 131: { /* flock */
            uint32_t slot = regs[0], how = regs[1];
            if (slot >= ios_nofile_default || !ios_fds[slot]) return ios_bsd_result64(regs, flags, -9);
            int op = how & 8 ? LOCK_UN : how & 2 ? LOCK_EX : how & 1 ? LOCK_SH : 0;
            if (!op) return ios_bsd_result64(regs, flags, -9);
            if (how & 4) op |= LOCK_NB;
            int result = flock(ios_fds[slot]-1, op);
            return ios_bsd_result64(regs, flags, !result ? 0 : errno == EWOULDBLOCK ? -35 : -errno);
        }
        case 201: { /* ftruncate */
            uint32_t slot = regs[0];
            if ((int64_t)regs[1] < 0) return ios_bsd_result64(regs, flags, -22);
            if (slot >= ios_nofile_default || !ios_fds[slot]) return ios_bsd_result64(regs, flags, -9);
            return ios_bsd_result64(regs, flags, ftruncate(ios_fds[slot]-1, (off_t)regs[1]) ? -errno : 0);
        }
        case 430: { /* fileport_makeport */
            unsigned slot = regs[0];
            int fd = ios_host_fd(slot);
            if (fd < 0) return ios_bsd_result64(regs,flags,-9);
            struct stat st;
            if (fstat(fd,&st)) return ios_bsd_result64(regs,flags,-ios_errno(errno));
            if (!(st.st_mode & S_IFMT) || ios_necp_fd[slot])
                return ios_bsd_result64(regs,flags,-22);
            if (ios_fd_guards[slot].attrs & 8) return ios_fd_guard_violation(slot,"fileport");
            void *out = arm_exec_a64_image_pointer(regs[1],4,2);
            if (!out) return ios_bsd_result64(regs,flags,-14);
            int copy = fcntl(fd,F_DUPFD_CLOEXEC,0);
            if (copy < 0) return ios_bsd_result64(regs,flags,-35);
            uint32_t name = ios_port_acquire(IOS_FILEPORT);
            if (!name) { close(copy); return ios_bsd_result64(regs,flags,-35); }
            struct ios_port *entry = &ios_ports[(name>>8)-1];
            entry->backing_fd_plus_one = copy+1;
            entry->file_data_volume = ios_fd_data_volume[slot];
            memcpy(out,&name,4);
            return ios_bsd_result64(regs,flags,0);
        }
        case 431: { /* fileport_makefd */
            uint32_t name = regs[0];
            if (!ios_port_is(name,IOS_FILEPORT)) return ios_bsd_result64(regs,flags,-22);
            struct ios_port *entry = &ios_ports[(name>>8)-1];
            int fd = fcntl(entry->backing_fd_plus_one-1,F_DUPFD_CLOEXEC,0);
            if (fd < 0) return ios_bsd_result64(regs,flags,-ios_errno(errno));
            int slot = ios_install_fd(fd,1);
            if (slot >= 0) ios_fd_data_volume[slot] = entry->file_data_volume;
            return ios_bsd_result64(regs,flags,slot);
        }
        case 444:
            return ios_bsd_result64(regs, flags, ios_change_fdguard64(regs));
        case 41: { /* dup: share the open file description and clear FD_CLOEXEC in the guest. */
            uint64_t source = regs[0];
            if (source >= ios_nofile_default || !ios_fds[source]) return ios_bsd_result64(regs,flags,-9);
            if (ios_fd_guards[source].attrs & 2) return ios_fd_guard_violation(source, "dup");
            if (ios_necp_fd[source]) break;
            int fd = fcntl(ios_fds[source]-1,F_DUPFD_CLOEXEC,0);
            if (fd < 0) return ios_bsd_result64(regs,flags,-errno);
            int slot = ios_install_fd(fd,0);
            if (slot >= 0) ios_fd_data_volume[slot] = ios_fd_data_volume[source];
            return ios_bsd_result64(regs,flags,slot);
        }
        case 95: case 408: { /* fsync / fsync_nocancel */
            uint64_t slot = regs[0];
            if (slot >= ios_nofile_default || !ios_fds[slot]) return ios_bsd_result64(regs,flags,-9);
            return ios_bsd_result64(regs,flags,fsync(ios_fds[slot]-1) ? -ios_errno(errno) : 0);
        }
        case 3: case 396: case 4: case 397: case 6: case 399: case 153: case 414: case 154: case 415: case 442: {
            uint64_t slot = regs[0];
            if (slot >= ios_nofile_default || !ios_fds[slot]) return ios_bsd_result64(regs, flags, -9);
            int fd = ios_fds[slot]-1;
            if (regs[16] == 6 || regs[16] == 399 || regs[16] == 442) {
                if (regs[16] == 442) {
                    const uint8_t *guard = arm_exec_a64_image_pointer(regs[1], 8, 1);
                    if (!guard) return ios_bsd_result64(regs, flags, -14);
                    if (!ios_fd_guards[slot].id) return ios_bsd_result64(regs, flags, -22);
                    if (read_le64(guard) != ios_fd_guards[slot].id) return ios_bsd_result64(regs, flags, -1);
                } else if (ios_fd_guards[slot].attrs & 1) return ios_fd_guard_violation(slot, "close");
                ios_fds[slot] = 0;
                ios_necp_close(slot);
                ios_netsrc_close(slot);
                ios_fd_cloexec[slot] = 0;
                return ios_bsd_result64(regs, flags, close(fd) ? -errno : 0);
            }
            if (ios_necp_fd[slot]) return ios_bsd_result64(regs, flags, -6);
            if (regs[2] > INT_MAX) return ios_bsd_result64(regs, flags, -22);
            int positional_write = regs[16] == 154 || regs[16] == 415;
            int writing = regs[16] == 4 || regs[16] == 397 || positional_write;
            if (writing && (ios_fd_guards[slot].attrs & 16)) return ios_fd_guard_violation(slot, "write");
            void *buf = arm_exec_a64_image_pointer(regs[1], regs[2], writing ? 1 : 2);
            if (!buf && regs[2]) return ios_bsd_result64(regs, flags, -14);
            ssize_t n;
            if (positional_write) n = pwrite(fd, buf, regs[2], (off_t)regs[3]);
            else if (regs[16] == 153 || regs[16] == 414) n = pread(fd, buf, regs[2], (off_t)regs[3]);
            else n = writing ? write(fd, buf, regs[2]) : read(fd, buf, regs[2]);
            return ios_bsd_result64(regs, flags, n < 0 ? -ios_errno(errno) : n);
        }
        case 286: /* gettid: mobile threads inherit credentials without a per-thread override. */
            return ios_bsd_result64(regs, flags, -3);
        case 24: case 25: return ios_bsd_result64(regs, flags, ios_uid);
        case 43: case 47: return ios_bsd_result64(regs, flags, ios_gid);
        case 20: return ios_bsd_result64(regs, flags, getpid());
        }
    }
    if (immediate == 128 && (int64_t)regs[16] == -31 && (regs[1] & 1) && regs[2] >= 24) {
        const uint8_t *header = arm_exec_a64_image_pointer(regs[0], 24, 1);
        if (trace && header && read_le32(header+20) == 0x10000000 && regs[2] >= 44) {
            const uint8_t *m = arm_exec_a64_image_pointer(regs[0], regs[2], 1);
            if (m && read_le32(m+32) == 0xf000 && ios_xpc_extent(m+32,regs[2]-32) == regs[2]-32) {
                const uint8_t *p = m+44, *end = m+regs[2];
                fprintf(stderr,"[ios] unhandled XPC body:");
                for (uint32_t i = 32; i < regs[2]; i++) fputc(m[i] >= 32 && m[i] < 127 ? m[i] : '.', stderr);
                fputc('\n', stderr);
                fprintf(stderr,"[ios] unhandled XPC fields (pid %d):",(int)getpid());
                for (unsigned i=0;i<read_le32(m+40);i++) {
                    const uint8_t *nul = memchr(p,0,end-p);
                    if (!nul) break;
                    size_t key_size = ((size_t)(nul-p)+4)&~(size_t)3;
                    if (key_size > (size_t)(end-p)) break;
                    const uint8_t *value = p+key_size;
                    size_t n = ios_xpc_extent(value,end-value);
                    if (!n) break;
                    fprintf(stderr," %s(%#x)",(const char *)p,read_le32(value));
                    if (n == 12 && (read_le32(value) == 0x4000 || read_le32(value) == 0x3000))
                        fprintf(stderr,"=%llu",(unsigned long long)read_le64(value+4));
                    p = value+n;
                }
                fputc('\n',stderr);
            }
        }
        if (header && read_le32(header+20) == 2865 && regs[2] >= 44) {
            const uint8_t *args = arm_exec_a64_image_pointer(regs[0],regs[2],1);
            if (args) {
                fprintf(stderr,"[ios] unhandled IOConnect method selector=%u scalars=%u input:",
                        read_le32(args+32),read_le32(args+36));
                for (unsigned i=40;i+4<=regs[2] && i<320;i+=4) fprintf(stderr," %x",read_le32(args+i));
                fprintf(stderr," callers:");
                uint64_t fp = regs[29];
                for (unsigned i=0;i<12;i++) {
                    const uint8_t *frame = arm_exec_a64_image_pointer(fp,16,1);
                    if (!frame || read_le64(frame) <= fp) break;
                    fprintf(stderr," %#llx",(unsigned long long)read_le64(frame+8));
                    fp = read_le64(frame);
                }
                fputc('\n',stderr);
            }
        }
        if (header && trace && regs[2] > 24 && regs[2] < 512) {
            const uint8_t *m = arm_exec_a64_image_pointer(regs[0], regs[2], 1);
            fprintf(stderr, "[ios] unhandled mach_msg body:");
            for (uint32_t i = 24; m && i < regs[2]; i++) fprintf(stderr, " %02x", m[i]);
            uint32_t d = header ? read_le32(header+8) : 0;
            if (m && regs[2] >= 44 && read_le32(m+24) == 1 && m[39] == 1) { /* one out-of-line region: show its text */
                uint64_t at = read_le64(m+28);
                uint32_t n = read_le32(m+40) < 4096 ? read_le32(m+40) : 4096;
                const uint8_t *ool = arm_exec_a64_image_pointer(at, n, 1);
                fprintf(stderr, " ool(%u):", read_le32(m+40));
                for (uint32_t i = 0; ool && i < n; i++) fputc(ool[i] >= 32 && ool[i] < 127 ? ool[i] : '.', stderr);
            }
            fprintf(stderr, " kind=%d", (d>>8) && (d>>8) <= ios_port_count ? (int)ios_ports[(d>>8)-1].kind : -1);
            if ((d>>8) && (d>>8) <= ios_port_count) fprintf(stderr, " send_refs=%u transferred=%d remote=%d", (unsigned)ios_ports[(d>>8)-1].send_refs, ios_ports[(d>>8)-1].receive_transferred, ios_ports[(d>>8)-1].remote_receiver);
            fputc(10, stderr);
        }
        if (header) fprintf(stderr, "[ios] %s: unhandled mach_msg id=%u dest=%#x bits=%#x size=%u options=%#x\n",
                            ios_proc_comm, read_le32(header+20), read_le32(header+8), read_le32(header),
                            (unsigned)regs[2], (unsigned)regs[1]);
        if (header) {
            fprintf(stderr, "[ios] %s: unhandled mach_msg callers:", ios_proc_comm);
            uint64_t fp = regs[29];
            for (unsigned i=0;i<10;i++) {
                const uint8_t *frame = arm_exec_a64_image_pointer(fp,16,1);
                if (!frame || read_le64(frame) <= fp) break;
                fprintf(stderr," %#llx",(unsigned long long)read_le64(frame+8));
                fp = read_le64(frame);
            }
            fputc('\n', stderr);
        }
    }
    fprintf(stderr, "[ios] %s: unimplemented ARM64 svc %#x x16=%lld lr=%#llx args=%#llx,%#llx,%#llx,%#llx\n",
            ios_proc_comm, immediate, (long long)regs[16], (unsigned long long)regs[30],
            (unsigned long long)regs[0], (unsigned long long)regs[1],
            (unsigned long long)regs[2], (unsigned long long)regs[3]);
    fprintf(stderr, "[ios] %s: frames:", ios_proc_comm);
    for (uint64_t fp = regs[29], n = 0; n < 16; n++) {
        const uint8_t *frame = arm_exec_a64_image_pointer(fp,16,1);
        if (!frame) break;
        fprintf(stderr," %#llx",(unsigned long long)read_le64(frame+8));
        if (read_le64(frame) <= fp) break;
        fp = read_le64(frame);
    }
    fputc('\n', stderr);
    /* A one-way message for a launchd service nobody serves: launchd keeps it queued for a job that
     * never starts. The sender's send succeeds and no reply comes. */
    if (getenv("LUNARIA_TRACE_SVC") && immediate == 128 && (int64_t)regs[16] == -31)
    {
        const uint8_t *hm = arm_exec_a64_image_pointer(regs[0], 24, 1);
        uint32_t dn = hm ? read_le32(hm+8) : 0;
        fprintf(stderr, "[ios] unserved check: options=%#llx size=%llu dest=%#x ok=%d kind=%d refs=%u\n", (unsigned long long)regs[1], (unsigned long long)regs[2], dn,
                hm ? ios_service_destination(dn) : -1, (dn>>8)&&(dn>>8)<=ios_port_count?(int)ios_ports[(dn>>8)-1].kind:-1,
                (dn>>8)&&(dn>>8)<=ios_port_count?(unsigned)ios_ports[(dn>>8)-1].send_refs:0);
    }
    if (immediate == 128 && (int64_t)regs[16] == -31 && (regs[1] & 3) == 1 && regs[2] >= 24) {
        const uint8_t *m = arm_exec_a64_image_pointer(regs[0], 24, 1);
        if (m && ios_service_destination(read_le32(m+8))) {
            if (getenv("LUNARIA_TRACE_SVC"))
                fprintf(stderr, "[ios] %s: message id=%u to an unserved service %#x dropped\n",
                        ios_proc_comm, read_le32(m+20), read_le32(m+8));
            regs[0] = 0;
            return 0;
        }
    }
    /* An undefined BSD system call is not fatal to the process: the kernel answers ENOSYS. */
    if (immediate == 128 && (int64_t)regs[16] > 0) return ios_bsd_result64(regs, flags, -78);
    return -1;
}

static uint64_t ios_initial_stack64(uint64_t stack, size_t size, uint64_t header, const char *path)
{
    if (ios_main_manifest) {
        char pid[24];
        snprintf(pid,sizeof pid,"%d",(int)getpid());
        const char *bundle = plist_get_string_ptr(plist_dict_get_item(ios_main_manifest,"CFBundleIdentifier"),NULL);
        if (bundle && setenv("LUNARIA_IOS_APP_BUNDLE_ID",bundle,1)) return 0;
        if (setenv("LUNARIA_IOS_APP_PID",pid,1) || setenv("LUNARIA_IOS_APP_EXEC",path,1)) return 0;
    }
    unsigned long long entropy[3];
    if (getentropy(entropy, sizeof entropy)) return 0;
    char guard[40], malloc_entropy[80], stack_info[112], executable[PATH_MAX+32];
    snprintf(executable, sizeof executable, "executable_path=%s", path);
    snprintf(guard, sizeof guard, "stack_guard=0x%llx", entropy[0] & ~0xff00ull);
    snprintf(malloc_entropy, sizeof malloc_entropy, "malloc_entropy=0x%llx,0x%llx",
             entropy[1], entropy[2]);
    snprintf(stack_info, sizeof stack_info, "main_stack=0x%llx,0x%zx,0x%llx,0x%zx",
             (unsigned long long)(stack+size), size, (unsigned long long)stack, size);
    const char *strings[] = {executable, guard, malloc_entropy, stack_info};
    /* argc, argv[0], NULL, envp[...], NULL, apple[4], NULL. The app, and only the app, gets host Metal;
     * LUNARIA_IOS_GUEST_ENV adds one more variable for debugging, e.g. DYLD_PRINT_LIBRARIES=1. */
    static const char insert[] = "DYLD_INSERT_LIBRARIES=/usr/lib/libMetalHost.dylib";
    const char *environment[8];
    unsigned nenv = 0;
    /* This device runs no logd: unified logging is switched off, as it is for a process run without one. */
    environment[nenv++] = "OS_ACTIVITY_MODE=disable";
    /* LUNARIA_IOS_ENV="NAME=value": one more variable for the guest's environment (diagnostics, tuning). */
    if (getenv("LUNARIA_IOS_ENV")) environment[nenv++] = getenv("LUNARIA_IOS_ENV");
    int is_app = !strncmp(path, "/var/containers/Bundle/Application/", 34);
    char home[PATH_MAX], temporary[PATH_MAX], cf_home[PATH_MAX];
    if (is_app) {
        const char *container = ios_host_data_virtual();
        snprintf(home, sizeof home, "HOME=%s", container);
        snprintf(cf_home, sizeof cf_home, "CFFIXED_USER_HOME=%s", container);
        snprintf(temporary, sizeof temporary, "TMPDIR=%s/tmp/", container);
        environment[nenv++] = home;
        environment[nenv++] = cf_home;
        environment[nenv++] = temporary;
    }
    if (!getenv("LUNARIA_IOS_NO_HOST_METAL") && is_app) {
        int fd = ios_root_open("/usr/lib/libMetalHost.dylib", O_RDONLY);
        if (fd >= 0) { close(fd); environment[nenv++] = insert; }
    }
    if (is_app && getenv("LUNARIA_IOS_GUEST_ENV")) environment[nenv++] = getenv("LUNARIA_IOS_GUEST_ENV");
    uint64_t words[6 + sizeof environment / sizeof *environment + sizeof strings / sizeof *strings] = {header, 1};
    uint64_t sp = stack+size;
    for (unsigned i = 0; i < nenv; i++) {
        size_t n = strlen(environment[i])+1;
        sp -= n;
        memcpy((void *)(uintptr_t)sp, environment[i], n);
        words[4+i] = sp;
    }
    unsigned apple = 5 + nenv;
    for (size_t i = 0; i < sizeof strings/sizeof strings[0]; ++i) {
        size_t n = strlen(strings[i])+1;
        sp -= n;
        memcpy((void *)(uintptr_t)sp, strings[i], n);
        words[apple+i] = sp;
    }
    words[2] = words[apple] + sizeof "executable_path=" - 1;
    size_t used = (apple + 5) * sizeof words[0]; /* apple[4] and the final NULL */
    sp = (sp-used) & ~UINT64_C(15);
    memcpy((void *)(uintptr_t)sp, words, used);
    return sp;
}

static const uint8_t *ios_arm64_slice(const uint8_t *file, size_t size, size_t *length)
{
    if (!file || size < 8) return NULL;
    if (read_be32(file) == 0xcafebabe) {
        uint32_t count = read_be32(file+4);
        if (count > (size-8)/20) return NULL;
        const uint8_t *arch = file+8;
        while (count && read_be32(arch) != 0x0100000c) { arch += 20; count--; }
        if (!count) return NULL;
        size_t off = read_be32(arch+8), len = read_be32(arch+12);
        if (!cache_range(size, off, len)) return NULL;
        file += off;
        size = len;
    }
    if (size < 32 || read_le32(file) != 0xfeedfacf || read_le32(file+4) != 0x0100000c)
        return NULL;
    *length = size;
    return file;
}

/* XNU transfers control to MH_DYLINKER's thread PC, with the application
 * header preceding argc, argv, envp and the apple vector on the stack. */
static const uint8_t ios_commpage64[16384] = {
    [0x25] = 14, [0x34] = 1, [0x35] = 1, [0x36] = 1, [0x37] = 14
};

static int ios_start_dyld64(const char *loader, uint64_t main_header, const char *path)
{
    int fd = open(loader, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return EXIT_FAILURE;
    struct stat st;
    uint8_t *file = MAP_FAILED;
    size_t file_size = 0;
    if (!fstat(fd, &st) && st.st_size >= 32 && (uintmax_t)st.st_size <= SIZE_MAX) {
        file_size = st.st_size;
        file = mmap(NULL, file_size, PROT_READ, MAP_PRIVATE, fd, 0);
    }
    close(fd);
    if (file == MAP_FAILED) return EXIT_FAILURE;
    int result = EXIT_FAILURE;
    size_t size;
    const uint8_t *image = ios_arm64_slice(file, file_size, &size);
    if (!image) goto done;
    if (size < 32 || read_le32(image) != 0xfeedfacf || read_le32(image+4) != 0x0100000c ||
        read_le32(image+12) != 7 || read_le32(image+20) > size-32) goto done;
    size_t end = 32 + (size_t)read_le32(image+20), pos = 32;
    uint64_t entry = 0, base = UINT64_MAX;
    for (uint32_t i = 0; i < read_le32(image+16); i++) {
        if (end-pos < 8) goto done;
        const uint8_t *cmd = image+pos;
        uint32_t type = read_le32(cmd), len = read_le32(cmd+4);
        if (len < 8 || (len & 7) || len > end-pos) goto done;
        if (type == 0x19) {
            if (len < 72 || !cache_range(size, read_le64(cmd+40), read_le64(cmd+48)) ||
                read_le64(cmd+48) > read_le64(cmd+32)) goto done;
            if (!read_le64(cmd+40) && read_le64(cmd+48)) base = read_le64(cmd+24);
        } else if (type == 5) {
            if (len < 288 || read_le32(cmd+8) != 6 || read_le32(cmd+12) != 68) goto done;
            entry = read_le64(cmd+272);
        }
        pos += len;
    }
    if (pos != end || base == UINT64_MAX || entry < base) goto done;
    const uint64_t load = UINT64_C(0x120000000), stack = UINT64_C(0x16f800000);
    const size_t stack_size = 8u << 20;
    for (pos = 32; pos < end; pos += read_le32(image+pos+4)) {
        const uint8_t *cmd = image+pos;
        if (read_le32(cmd) != 0x19 || !read_le64(cmd+32)) continue;
        uint64_t offset = read_le64(cmd+24) - base;
        if (offset > UINT64_MAX - load ||
            arm_exec_a64_image_segment(load+offset, read_le64(cmd+32), read_le32(cmd+60),
                image+read_le64(cmd+40), read_le64(cmd+48))) break;
    }
    if (pos == end && !arm_exec_a64_image_segment(stack, stack_size, 3, image, 0)) {
        uint64_t sp = ios_initial_stack64(stack, stack_size, main_header, path);

        if (sp) {
            ios_images64[1] = (struct ios_process_image64){image, load-base, "/usr/lib/dyld", loader};
            fprintf(stderr, "[ios] starting ARM64 dyld at %#llx\n", (unsigned long long)(load+entry-base));
            result = arm_exec_a64_image_start(load+entry-base, sp, ios_svc64, ios_poll_events,
                        UINT64_C(0xfffffff0001fc000), ios_commpage64, sizeof ios_commpage64);
            ios_images64[1].header = NULL;
        }
        ios_vm_unmap64(stack, stack_size);
    }
    for (size_t at = 32; at < pos; at += read_le32(image+at+4)) {
        const uint8_t *cmd = image+at;
        if (read_le32(cmd) == 0x19 && read_le64(cmd+32))
            ios_vm_unmap64(load+(read_le64(cmd+24)-base), read_le64(cmd+32));
    }
done:
    munmap(file, file_size);
    return result;
}

/* Rebase the embedded dylib's pointer slots after loading it at a slide. */
static int ios_rebase_runtime64(const uint8_t **segments, unsigned count, uint64_t slide,
                                const uint8_t *p, const uint8_t *end)
{
    unsigned segment = count;
    uint64_t offset = 0;
    while (p < end) {
        unsigned op = *p++, imm = op & 15;
        uint64_t repeat = 1, skip = 0;
        switch (op >> 4) {
        case 0: return 0;
        case 1: if (imm != 1) return -1; continue;
        case 2:
            segment = imm;
            if (segment >= count || bind_leb(&p,end,0,&offset)) return -1;
            continue;
        case 3:
            if (bind_leb(&p,end,0,&skip) || skip > UINT64_MAX-offset) return -1;
            offset += skip;
            continue;
        case 4: offset += imm * 8; continue;
        case 5: repeat = imm; break;
        case 6: if (bind_leb(&p,end,0,&repeat)) return -1; break;
        case 7: if (bind_leb(&p,end,0,&skip)) return -1; break;
        case 8:
            if (bind_leb(&p,end,0,&repeat) || bind_leb(&p,end,0,&skip)) return -1;
            break;
        default: return -1;
        }
        if (segment >= count) return -1;
        while (repeat--) {
            const uint8_t *cmd = segments[segment];
            if (!cache_range(read_le64(cmd+32),offset,8)) return -1;
            void *slot = arm_exec_a64_image_pointer(slide+read_le64(cmd+24)+offset,8,3);
            if (!slot) return -1;
            uint64_t value = read_le64(slot)+slide;
            memcpy(slot,&value,8);
            offset += 8+skip;
        }
    }
    return 0;
}

/* The dylibs inside a 64-bit app: each is mapped wherever the emulator has room, rebased, then bound to the
 * other app dylibs and to the host's own implementation of the system. */
#define IOS_APP_LIBS 64
struct ios_app_lib {
    struct ios_exports exports;
    const uint8_t *image;
    uint64_t slide, span;
    size_t image_size;
    const uint8_t *segments[16];
    unsigned segment_count;
};
struct ios_app_libs {
    struct ios_app_lib lib[IOS_APP_LIBS];
    unsigned count, order[IOS_APP_LIBS], ordered;
    char directory[PATH_MAX];
};

static int ios_app_load64_file(struct ios_app_libs *set, const char *install, const char *path);
static int ios_app_load64(struct ios_app_libs *set, const char *install)
{
    for (unsigned i = 0; i < set->count; i++)
        if (!strcmp(set->lib[i].exports.install_name, install)) return 0;
    if (strncmp(install, "@rpath/", 7) || set->count == IOS_APP_LIBS) return -1;
    char path[PATH_MAX];
    if (snprintf(path, sizeof path, "%s/%s", set->directory, install+7) >= (int)sizeof path) return -1;
    return ios_app_load64_file(set, install, path);
}
static int ios_app_load64_file(struct ios_app_libs *set, const char *install, const char *path)
{
    for (unsigned i = 0; i < set->count; i++)
        if (!strcmp(set->lib[i].exports.install_name, install)) return 0;
    if (set->count == IOS_APP_LIBS) return -1;
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    struct stat st;
    uint8_t *file = MAP_FAILED;
    if (fd >= 0 && !fstat(fd, &st) && st.st_size >= 32) file = mmap(NULL, st.st_size, PROT_READ, MAP_PRIVATE, fd, 0);
    if (fd >= 0) close(fd);
    if (file == MAP_FAILED) { fprintf(stderr, "[ios] cannot open %s\n", path); return -1; }
    size_t size;
    const uint8_t *image = ios_arm64_slice(file, st.st_size, &size);
    if (!image || size < 32 || read_le32(image) != 0xfeedfacf || read_le32(image+12) != 6 ||
        read_le32(image+20) > size-32) { fprintf(stderr, "[ios] %s is not an ARM64 dylib\n", path); return -1; }
    struct ios_app_lib *lib = &set->lib[set->count];
    memset(lib, 0, sizeof *lib);
    lib->image = image;
    const uint8_t *cmd = image+32, *info = NULL;
    for (uint32_t i = 0; i < read_le32(image+16); i++, cmd += read_le32(cmd+4)) {
        uint32_t type = read_le32(cmd);
        if (type == 0x19 && lib->segment_count < 16) {
            uint64_t end = read_le64(cmd+24)+read_le64(cmd+32);
            if (end > lib->span) lib->span = end;
            lib->segments[lib->segment_count++] = cmd;
        } else if (type == 0xd) lib->exports.install_name = (const char *)cmd+read_le32(cmd+8);
        else if (type == 0x22 || type == 0x80000022) info = cmd;
    }
    if (!lib->span || !info || !lib->exports.install_name) return -1;
    /* The Swift runtime is Apple's and cannot be supplied: a Swift component stays unloaded, as an optional
     * framework that failed to load would, and the app's own ObjC code copes with its absence. */
    cmd = image+32;
    for (uint32_t i = 0; i < read_le32(image+16); i++, cmd += read_le32(cmd+4))
        if (ios_dependency_command(read_le32(cmd)) &&
            !strncmp((const char *)cmd+read_le32(cmd+8), "/usr/lib/swift/", 15)) {
            fprintf(stderr, "[ios] %s needs the Swift runtime: not loaded\n", install);
            lib->image_size = size;
            lib->exports.header = image;
            lib->exports.trie = NULL;
            lib->exports.size = 0;
            lib->span = 0;
            lib->segment_count = 0;
            set->order[set->ordered++] = set->count++;
            return 0;
        }
    lib->span = (lib->span+16383) & ~UINT64_C(16383);
    uint64_t base = arm_exec_a64_image_allocate(0, lib->span, 0x3fff, 0, 1);
    if (!base) return -1;
    arm_exec_a64_image_unmap(base, lib->span);
    lib->slide = base;
    for (unsigned i = 0; i < lib->segment_count; i++) {
        cmd = lib->segments[i];
        if (!read_le64(cmd+32) || !memcmp(cmd+8, "__LINKEDIT", 11)) continue;
        if (arm_exec_a64_image_segment(base+read_le64(cmd+24), read_le64(cmd+32), read_le32(cmd+60),
                image+read_le64(cmd+40), read_le64(cmd+48))) {
            fprintf(stderr, "[ios] cannot map %s segment %.16s\n", install, cmd+8);
            return -1;
        }
    }
    const uint8_t *rebases = image+read_le32(info+8);
    if (ios_rebase_runtime64(lib->segments, lib->segment_count, base, rebases, rebases+read_le32(info+12))) {
        fprintf(stderr, "[ios] cannot rebase %s\n", install);
        return -1;
    }
    lib->exports.header = image;
    lib->exports.trie = image+read_le32(info+40);
    lib->exports.size = read_le32(info+44);
    lib->exports.base = base;
    if (getenv("LUNARIA_TRACE_IOS_IMAGES"))
        fprintf(stderr, "[ios] image %#llx-%#llx %s\n", (unsigned long long)base, (unsigned long long)(base+lib->span), install);
    unsigned self = set->count++;
    cmd = image+32;
    for (uint32_t i = 0; i < read_le32(image+16); i++, cmd += read_le32(cmd+4))
        if (ios_dependency_command(read_le32(cmd)) && read_le32(cmd) != 0x80000018 &&
            !strncmp((const char *)cmd+read_le32(cmd+8), "@rpath/", 7) &&
            ios_app_load64(set, (const char *)cmd+read_le32(cmd+8))) return -1;
    set->order[set->ordered++] = self;           /* dependencies first */
    return 0;
}

/* Pointer sections hold rebased addresses. Offset sections are relative to __TEXT. */
static size_t ios_segment_initializers64(const uint8_t *cmd, uint64_t slide, uint64_t text,
                                         uint64_t *out, size_t room)
{
    size_t n = 0;
    for (uint32_t j = 0; j < read_le32(cmd+64) && n < room; j++) {
        const uint8_t *section = cmd+72+80*j;
        unsigned type = read_le32(section+64) & 255;
        if (type != 9 && type != 0x16) continue;
        unsigned width = type == 9 ? 8 : 4;
        uint64_t address = slide+read_le64(section+32), count = read_le64(section+40)/width;
        if (!count) continue;
        size_t take = count < room-n ? count : room-n;
        if (!out) { n += take; continue; }
        const uint8_t *base = arm_exec_a64_image_pointer(address, take*width, 1);
#if __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
        if (base && type == 9) {
            memcpy(out+n, base, take*width);
            n += take;
            continue;
        }
#endif
        /* A partially mapped section can still contain readable entries. */
        for (uint64_t k = 0; k < count && n < room; k++) {
            const uint8_t *slot = base ? base+k*width : arm_exec_a64_image_pointer(address+k*width, width, 1);
            if (slot) out[n++] = type == 9 ? read_le64(slot) : text+read_le32(slot);
        }
    }
    return n;
}

/* Count from section headers first, then write directly into the bootstrap.
 * The second pass can return fewer entries if a mapping has gaps. */
enum { IOS_INIT_LIMIT = 4096 };
static size_t ios_library_initializers64(const struct ios_app_libs *set, uint64_t *out, size_t room)
{
    size_t n = 0;
    for (unsigned i = 0; i < set->ordered && n < room; i++) {
        const struct ios_app_lib *lib = &set->lib[set->order[i]];
        for (unsigned j = 0; j < lib->segment_count && n < room; j++)
            n += ios_segment_initializers64(lib->segments[j], lib->slide, lib->slide,
                                            out ? out+n : NULL, room-n);
    }
    return n;
}

/* LC_MAIN takes main(argc, argv, envp, apple). Bootstrap these arguments
 * from the Darwin process stack, and terminate via BSD exit on return. */
static uint64_t *ios_bootstrap64(const uint8_t *image, uint64_t header, uint64_t entry, const struct ios_app_libs *set, size_t *bytes)
{
    static const uint32_t bootstrap[] = {
        0xf94007f3, 0x910043f4, /* x19 = argc, x20 = argv */
        0x8b130e95, 0x910022b5, /* x21 = &argv[argc+1] */
        0xaa1503f6, 0xf84086c4, 0xb5ffffe4, /* advance x22 past envp */
        0x10000177,             /* adr x23, target list */
        0xf84086f0,             /* next: ldr x16,[x23],#8 */
        0xaa1303e0, 0xaa1403e1, 0xaa1503e2, 0xaa1603e3, /* restore the four arguments */
        0xd63f0200, 0xf94002e4, 0xb5ffff24, /* call, loop if another target follows */
        0xd2800030, 0xd4001001  /* exit(main(...)) */
    };
    _Static_assert(sizeof bootstrap % sizeof(uint64_t) == 0, "aligned target list");
    size_t libraries = ios_library_initializers64(set, NULL, IOS_INIT_LIMIT);
    size_t capacity = libraries;
    /* Validate file-backed sections before reserving space for their targets. */
    for (const uint8_t *c = image+32; c < image+32+read_le32(image+20); c += read_le32(c+4)) {
        if (read_le32(c) != 0x19) continue;
        for (uint32_t j = 0; j < read_le32(c+64); j++) {
            const uint8_t *section = c+72+80*j;
            unsigned type = read_le32(section+64)&255;
            uint64_t size = read_le64(section+40);
            if (type != 9 && type != 0x16) continue;
            unsigned width = type == 9 ? 8 : 4;
            uint64_t offset = read_le32(section+48), fileoff = read_le64(c+40);
            if ((type == 9 && size%8) || offset < fileoff || !cache_range(read_le64(c+48), offset-fileoff, size) ||
                size/width > (SIZE_MAX-sizeof bootstrap-16384-16)/8-capacity) return NULL;
            capacity += size/width;
        }
    }
    uint64_t *code = malloc(sizeof bootstrap + (capacity+2)*8);
    if (!code) return NULL;
    memcpy(code, bootstrap, sizeof bootstrap);
    uint64_t *targets = code + sizeof bootstrap/8;
    size_t n = ios_library_initializers64(set, targets, libraries);
    /* The executable follows its dependencies. Use only its rebased pointers. */
    for (const uint8_t *c = image+32; c < image+32+read_le32(image+20); c += read_le32(c+4)) {
        if (read_le32(c) != 0x19) continue;
        n += ios_segment_initializers64(c, 0, header, targets+n, capacity-n);
    }
    targets[n++] = entry;
    targets[n++] = 0;
    *bytes = sizeof bootstrap + n*8;
    return code;
}

static int ios_start_main64(const uint8_t *image, uint64_t header, uint64_t entry, const char *path,
                            const struct ios_app_libs *set)
{
    size_t bytes;
    uint64_t *code = ios_bootstrap64(image, header, entry, set, &bytes);
    if (!code) return EXIT_FAILURE;
    const uint64_t stack = UINT64_C(0x16f800000);
    const size_t extent = 8u << 20, code_size = (bytes+16383) & ~(size_t)16383;
    if (code_size > stack) { free(code); return EXIT_FAILURE; }
    const uint64_t start = stack-code_size;
    int mapped = arm_exec_a64_image_segment(start,code_size,5,(const uint8_t *)code,bytes);
    free(code);
    if (mapped) return EXIT_FAILURE;
    int result = EXIT_FAILURE;
    if (!arm_exec_a64_image_segment(stack,extent,3,image,0)) {
        uint64_t sp = ios_initial_stack64(stack,extent,header,path);
        if (sp) result = arm_exec_a64_image_start(start,sp,ios_svc64,ios_poll_events,
            UINT64_C(0xfffffff0001fc000),ios_commpage64,sizeof ios_commpage64);
        ios_vm_unmap64(stack,extent);
    }
    ios_vm_unmap64(start,code_size);
    return result;
}

/* dlsym over everything the app loaded: the main image first, then its frameworks in load order. */
static const struct ios_exports *ios_dl_main;
static const struct ios_app_libs *ios_dl_set;

/* dyld's image list for a 64-bit app: index 0 is the main executable, then its frameworks in load order. */
static char ios_dyld_main_path[PATH_MAX];
static uint64_t ios_dyld_main_text;
static uint64_t ios_dyld_names[IOS_APP_LIBS+1];
static unsigned ios_dyld_image(uint64_t index)      /* the framework slot of image `index`, or ~0 for the executable */
{
    return index ? (unsigned)index-1 : ~0u;
}
static void h64_dyld_image_count(ios_reg *r)
{
    unsigned n = 1;
    for (unsigned i = 0; ios_dl_set && i < ios_dl_set->count; i++) n += ios_dl_set->lib[i].segment_count != 0;
    r[0] = n;
}
static void h64_dyld_image_name(ios_reg *r)
{
    unsigned slot = ios_dyld_image(r[0]);
    if (r[0] > IOS_APP_LIBS || (slot != ~0u && (!ios_dl_set || slot >= ios_dl_set->count))) { r[0] = 0; return; }
    if (!ios_dyld_names[r[0]]) {
        char virtual_path[PATH_MAX];
        if (slot == ~0u) snprintf(virtual_path, sizeof virtual_path, "%s", ios_dyld_main_path);
        else snprintf(virtual_path, sizeof virtual_path, "%s/Frameworks/%s", ios_host_bundle_virtual(),
                      ios_dl_set->lib[slot].exports.install_name+7);
        ios_dyld_names[r[0]] = ios_strdup(virtual_path);
    }
    r[0] = ios_dyld_names[r[0]];
}
static void h64_dyld_image_header(ios_reg *r)
{
    unsigned slot = ios_dyld_image(r[0]);
    if (slot == ~0u) r[0] = ios_dyld_main_text;
    else if (ios_dl_set && slot < ios_dl_set->count) r[0] = ios_dl_set->lib[slot].slide;
    else r[0] = 0;
}
static void h64_dyld_image_slide(ios_reg *r)
{
    unsigned slot = ios_dyld_image(r[0]);
    r[0] = slot != ~0u && ios_dl_set && slot < ios_dl_set->count ? ios_dl_set->lib[slot].slide : 0;
}

int ios_dl_lookup64(const char *name, uint64_t *address)
{
    char symbol[256];
    if (!ios_dl_main || snprintf(symbol, sizeof symbol, "_%s", name) >= (int)sizeof symbol) return 0;
    if (ios_export_address(ios_dl_main, symbol, address, NULL, 1)) return 1;
    for (unsigned i = 0; ios_dl_set && i < ios_dl_set->count; i++)
        if (ios_dl_set->lib[i].segment_count &&
            ios_export_address(&ios_dl_set->lib[i].exports, symbol, address, &ios_dl_set->lib[0].exports, IOS_APP_LIBS)) {
            return 1;
        }
    return 0;
}

/* The classes a skipped component defines are named in its __objc_classname section; they exist as classes that
 * answer nil, as the classes of an optional framework that is not installed would. */
extern ios_va ios_objc_class_cell(const char *name, int meta);
static unsigned ios_declare_absent_classes(const struct ios_app_lib *lib, unsigned room)
{
    const uint8_t *image = lib->image;
    for (const uint8_t *c = image+32; room && c < image+32+read_le32(image+20); c += read_le32(c+4)) {
        if (read_le32(c) != 0x19) continue;
        for (uint32_t j = 0; j < read_le32(c+64); j++) {
            const uint8_t *section = c+72+80*j;
            if (memcmp(section, "__objc_classname", 16)) continue;
            size_t offset = read_le32(section+48);
            uint64_t bytes = read_le64(section+40);
            if (offset > lib->image_size || bytes > lib->image_size-offset) continue;
            const char *name = (const char *)image+offset, *end = name+bytes;
            while (room && name < end && *name) {
                const char *nul = memchr(name, 0, end-name);
                if (!nul) break;
                ios_objc_class_cell(name, 0);
                --room;
                name = nul+1;
            }
        }
    }
    return room;
}

/* Register the ObjC classes and categories of one 64-bit image (sections hold 8-byte pointers).  Like dyld, make
 * every selector reference point at the one string that names the selector, so that code compares SELs by address. */
extern int ios_objc_load(uint64_t, uint64_t, uint64_t, uint64_t);
static void ios_load_objc64(const uint8_t *image, uint64_t slide)
{
    uint64_t list[2] = {0}, count[2] = {0};
    for (const uint8_t *c = image+32; c < image+32+read_le32(image+20); c += read_le32(c+4)) {
        if (read_le32(c) != 0x19) continue;
        for (uint32_t j = 0; j < read_le32(c+64); j++) {
            const uint8_t *section = c+72+80*j;
            if (!strncmp((const char *)section, "__objc_selrefs", 16)) {
                uint64_t *ref = (uint64_t *)(slide+read_le64(section+32));
                for (uint64_t k = 0; k < read_le64(section+40)/8; k++)
                    if (ref[k]) ref[k] = ios_objc_sel((const char *)ref[k]);
                continue;
            }
            int which = !strncmp((const char *)section, "__objc_classlist", 16) ? 0 :
                        !strncmp((const char *)section, "__objc_catlist", 14) ? 1 : -1;
            if (which < 0) continue;
            list[which] = slide+read_le64(section+32);
            count[which] = read_le64(section+40)/8;
        }
    }
    if (count[0] || count[1]) ios_objc_load(list[0], count[0], list[1], count[1]);
}

/* dyld interposing: a library's __interpose pairs {replacement, replacee} redirect every other image's binding of
 * the replacee (found in its pointer sections) to the replacement. */
static void ios_interpose_in(const uint8_t *image, uint64_t slide, const uint64_t (*pairs)[2], size_t count)
{
    for (const uint8_t *c = image+32; c < image+32+read_le32(image+20); c += read_le32(c+4)) {
        if (read_le32(c) != 0x19) continue;
        for (uint32_t j = 0; j < read_le32(c+64); j++) {
            const uint8_t *section = c+72+80*j;
            unsigned type = read_le32(section+64) & 255;
            if (type != 6 && type != 7 && type != 1 && type != 0) continue;
            if (type == 0 || type == 1) {                       /* only the sections that hold bound pointers */
                if (strncmp((const char *)section, "__got", 5) && strncmp((const char *)section, "__auth_got", 10) &&
                    strncmp((const char *)section, "__la_symbol_ptr", 15)) continue;
            }
            uint64_t *slot = (uint64_t *)(slide+read_le64(section+32));
            for (uint64_t k = 0; k < read_le64(section+40)/8; k++)
                for (size_t n = 0; n < count; n++)
                    if (slot[k] == pairs[n][1]) slot[k] = pairs[n][0];
        }
    }
}
static void ios_interpose64(struct ios_app_libs *set, const uint8_t *main_image)
{
    for (unsigned i = 0; i < set->count; i++) {
        struct ios_app_lib *lib = &set->lib[i];
        if (!lib->segment_count) continue;
        for (unsigned s = 0; s < lib->segment_count; s++) {
            const uint8_t *c = lib->segments[s];
            for (uint32_t j = 0; j < read_le32(c+64); j++) {
                const uint8_t *section = c+72+80*j;
                if (strncmp((const char *)section, "__interpose", 12)) continue;
                const uint64_t (*pairs)[2] = (const uint64_t (*)[2])(lib->slide+read_le64(section+32));
                size_t count = read_le64(section+40)/16;
                for (unsigned k = 0; k < set->count; k++)
                    if (k != i && set->lib[k].segment_count) ios_interpose_in(set->lib[k].image, set->lib[k].slide, pairs, count);
                ios_interpose_in(main_image, 0, pairs, count);
            }
        }
    }
}

static int ios_run_standalone64(const uint8_t *image,uint64_t text,uint64_t entry,const char *path)
{
    static const uint8_t runtime[] = {
#include "ios_libcpp64.inc"
    };
    const uint64_t slide = UINT64_C(0x140000000);
    struct ios_exports lib = {.header = runtime, .base = slide};
    const uint8_t *cmd = runtime+32, *segments[16], *info = NULL;
    unsigned count = 0;
    int result = EXIT_FAILURE;
    for (unsigned i = 0; i < read_le32(runtime+16); i++, cmd += read_le32(cmd+4)) {
        switch (read_le32(cmd)) {
        case 0xd: lib.install_name = (const char *)cmd+read_le32(cmd+8); break;
        case 0x19:
            if (count == sizeof segments/sizeof *segments ||
                arm_exec_a64_image_segment(slide+read_le64(cmd+24),read_le64(cmd+32),
                    read_le32(cmd+60),runtime+read_le64(cmd+40),read_le64(cmd+48))) goto done;
            segments[count++] = cmd;
            break;
        case 0x80000022:
            info = cmd;
            lib.trie = runtime+read_le32(cmd+40);
            lib.size = read_le32(cmd+44);
            break;
        }
    }
    static struct ios_app_libs set;
    if (info && lib.install_name) {
        const uint8_t *rebases = runtime+read_le32(info+8);
        char host[PATH_MAX];
        ios_host_path(path, host, sizeof host);
        char *slash = strrchr(host, '/');
        if (slash) *slash = 0;
        snprintf(set.directory, sizeof set.directory, "%s/Frameworks", host);
        set.count = set.ordered = 0;
        struct ios_exports main_exports = {.header = image};
        for (const uint8_t *c = image+32; c < image+32+read_le32(image+20); c += read_le32(c+4)) {
            uint32_t type = read_le32(c);
            if (type == 0x22 || type == 0x80000022) {
                main_exports.trie = image+read_le32(c+40);
                main_exports.size = read_le32(c+44);
            } else if (type == 0x19 && !read_le64(c+40) && read_le64(c+48)) main_exports.base = read_le64(c+24);
        }
        ios_weak_main = &main_exports;
        snprintf(ios_dyld_main_path, sizeof ios_dyld_main_path, "%s", path);
        ios_dyld_main_text = text;
        {
            static const char *const names[] = { "__dyld_image_count", "__dyld_get_image_name", "__dyld_get_image_header",
                                                 "__dyld_get_image_vmaddr_slide" };
            static const ios_host_fn_t funcs[] = { h64_dyld_image_count, h64_dyld_image_name, h64_dyld_image_header, h64_dyld_image_slide };
            ios_host_add_functions(names, funcs, sizeof names / sizeof *names);
        }
        ios_dl_main = &main_exports;
        ios_dl_set = &set;
        int ok = !ios_rebase_runtime64(segments,count,slide,rebases,rebases+read_le32(info+12));
        /* Metal is not on this device: the host's Metal replaces it, interposed over the system's entry points. */
        char metal_path[PATH_MAX];
        const char *metal = getenv("LUNARIA_IOS_NO_HOST_METAL") ? NULL :
            ios_system_file64("LUNARIA_IOS_ROOT", "usr/lib/libMetalHost.dylib", metal_path);
        if (metal && ios_app_load64_file(&set, "/usr/lib/libMetalHost.dylib", metal)) ok = 0;
        const uint8_t *dep = image+32;
        for (uint32_t i = 0; ok && i < read_le32(image+16); i++, dep += read_le32(dep+4))
            if (ios_dependency_command(read_le32(dep)) && !strncmp((const char *)dep+read_le32(dep+8), "@rpath/", 7))
                ok = !ios_app_load64(&set, (const char *)dep+read_le32(dep+8));
        for (unsigned i = 0; i < set.count; i++)
            set.lib[i].exports.next = i+1 < set.count ? &set.lib[i+1].exports : NULL;
        lib.next = set.count ? &set.lib[0].exports : NULL;
        for (unsigned i = 0; ok && i < set.count; i++)
            if (set.lib[i].segment_count) ok = !ios_bind_image(set.lib[i].image, &lib, set.lib[i].slide);
        if (ok && !ios_bind_image(image,&lib,0)) {
            ios_interpose64(&set, image);
            ios_tls_register(image, 0);
            for (unsigned i = 0; i < set.count; i++)
                if (set.lib[i].segment_count) ios_tls_register(set.lib[i].image, set.lib[i].slide);
            for (unsigned i = 0; i < set.count; i++)
                if (set.lib[i].segment_count) ios_load_objc64(set.lib[i].image, set.lib[i].slide);
            ios_load_objc64(image, 0);
            /* Skipped images remain mapped. Register their names only after all real classes. */
            unsigned room = 4096;
            for (unsigned i = 0; i < set.count && room; i++)
                if (!set.lib[i].segment_count) room = ios_declare_absent_classes(&set.lib[i], room);

            result = ios_start_main64(image, text, entry, path, &set);
        }
    }
done:
    for (unsigned i = 0; i < set.count; i++) ios_vm_unmap64(set.lib[i].slide, set.lib[i].span);
    set.count = 0;
    while (count) {
        cmd = segments[--count];
        ios_vm_unmap64(slide+read_le64(cmd+24),read_le64(cmd+32));
    }
    return result;
}

/* Installed system images live alongside the Linux executable. */
static const char *ios_system_file64(const char *key, const char *name, char path[PATH_MAX])
{
    const char *override = getenv(key);
    if (override && *override) return override;
    ssize_t len = readlink("/proc/self/exe", path, PATH_MAX-1);
    if (len < 0 || len >= PATH_MAX-1) return NULL;
    path[len] = 0;
    char *slash = strrchr(path, '/');
    if (!slash) return NULL;
    size_t room = PATH_MAX - (size_t)(slash-path);
    if (snprintf(slash, room, "/syslib-ios/arm64/%s", name) >= (int)room) return NULL;
    return !access(path, R_OK) ? path : NULL;
}

static int ios_launch_arm64(const uint8_t *image, size_t size, const char *member)
{
    int result = EXIT_FAILURE;
    if (size < 32 || read_le32(image + 12) != 2 ||
        read_le32(image + 20) > size - 32) return EXIT_FAILURE;
    size_t end = 32 + (size_t)read_le32(image + 20), pos = 32;
    memset(ios_main_uuid, 0, sizeof ios_main_uuid);
    uint64_t text = 0, text_size = 0, entryoff = UINT64_MAX;
    for (uint32_t i = 0; i < read_le32(image + 16); ++i) {
        if (end - pos < 8) return EXIT_FAILURE;
        const uint8_t *cmd = image + pos;
        uint32_t type = read_le32(cmd), len = read_le32(cmd + 4);
        if (len < 8 || (len & 7) || len > end - pos) return EXIT_FAILURE;
        if (type == 0x19) { /* LC_SEGMENT_64 */
            if (len < 72 || read_le32(cmd + 64) > (len - 72) / 80) return EXIT_FAILURE;
            uint64_t addr = read_le64(cmd + 24), extent = read_le64(cmd + 32);
            uint64_t offset = read_le64(cmd + 40), used = read_le64(cmd + 48);
            if (!cache_range(size, offset, used) || used > extent ||
                extent > UINT64_MAX - addr) return EXIT_FAILURE;
            if (!memcmp(cmd + 8, "__TEXT", sizeof "__TEXT") && !offset &&
                (read_le32(cmd + 60) & 4)) {
                text = addr;
                text_size = used;
            }
        } else if (type == 0x80000022 || type == 0x22) {
            if (len != 48) return EXIT_FAILURE;
            for (unsigned f = 8; f < 48; f += 8)
                if (!cache_range(size, read_le32(cmd+f), read_le32(cmd+f+4))) return EXIT_FAILURE;
        } else if (type == 0x1d) { /* LC_CODE_SIGNATURE */
            if (len != 16) return EXIT_FAILURE;
            uint32_t offset = read_le32(cmd+8), bytes = read_le32(cmd+12);
            if (!cache_range(size,offset,bytes) || bytes < 12) return EXIT_FAILURE;
            const uint8_t *signature = image+offset;
            uint32_t extent = read_be32(signature+4), count = read_be32(signature+8);
            if (read_be32(signature) != 0xfade0cc0 || extent < 12 || extent > bytes ||
                count > (extent-12)/8) return EXIT_FAILURE;
            for (uint32_t j=0; j<count; j++) {
                const uint8_t *slot = signature+12+8*j;
                if (read_be32(slot) != 5) continue;
                uint32_t start = read_be32(slot+4);
                if (start > extent-8) return EXIT_FAILURE;
                const uint8_t *blob = signature+start;
                if (read_be32(blob) != 0xfade7171 || read_be32(blob+4) < 8 ||
                    read_be32(blob+4) > extent-start) return EXIT_FAILURE;
                ios_entitlements = blob;
                if (ios_main_manifest) {
                    plist_t entitlements = NULL;
                    plist_from_memory((const char *)blob+8, read_be32(blob+4)-8, &entitlements, NULL);
                    plist_t writes = plist_dict_get_item(entitlements,
                        "com.apple.security.exception.shared-preference.read-write");
                    plist_free(ios_shared_preference_writes);
                    ios_shared_preference_writes = writes ? plist_copy(writes) : NULL;
                    plist_free(entitlements);
                }
            }
        } else if (type == 0x1b) {
            if (len != 24) return EXIT_FAILURE;
            memcpy(ios_main_uuid, cmd+8, sizeof ios_main_uuid);
        } else if (ios_dependency_command(type)) {
            if (len < 24) return EXIT_FAILURE;
            uint32_t off = read_le32(cmd+8);
            if (off < 24 || off >= len || !memchr(cmd+off, 0, len-off)) return EXIT_FAILURE;
        } else if (type == 0x80000028) {
            if (len != 24 || entryoff != UINT64_MAX) return EXIT_FAILURE;
            entryoff = read_le64(cmd + 8);
        } else if (type == 0x2c && (len != 24 || read_le32(cmd + 16))) {
            return EXIT_FAILURE;
        }
        pos += len;
    }
    if (pos != end || entryoff >= text_size) return EXIT_FAILURE;
    for (pos = 32; pos < end; pos += read_le32(image + pos + 4)) {
        const uint8_t *cmd = image + pos;
        if (read_le32(cmd) != 0x19 || !read_le64(cmd + 32)) continue;
        if (!read_le64(cmd + 24) && !read_le32(cmd + 56) && !read_le64(cmd + 48))
            continue; /* __PAGEZERO has no backing store. */
        if (arm_exec_a64_image_segment(read_le64(cmd + 24), read_le64(cmd + 32),
                read_le32(cmd + 60), image + read_le64(cmd + 40), read_le64(cmd + 48))) {
            fprintf(stderr, "[ios] cannot map ARM64 segment %.16s\n", cmd + 8);
            break;
        }
    }
    if (pos == end) {
        clock_gettime(CLOCK_REALTIME, &ios_proc_start);
        ios_process_uniqueid++;
        fprintf(stderr, "[ios] mapped ARM64 %s, entry %#llx\n",
                member, (unsigned long long)(text + entryoff));
        struct ios_cache cache = {0};
        char cache_file[PATH_MAX], dyld_file[PATH_MAX];
        const char *path = ios_system_file64("LUNARIA_IOS_SHARED_CACHE", "System/Library/Caches/com.apple.dyld/dyld_shared_cache_arm64", cache_file);
        const char *dyld = ios_system_file64("LUNARIA_IOS_DYLD", "usr/lib/dyld", dyld_file);
        if (!dyld || getenv("LUNARIA_IOS_STANDALONE")) {
            char executable[PATH_MAX];
            int n = member[0] == '/' ? snprintf(executable,sizeof executable,"%s",member) :
                snprintf(executable,sizeof executable,"%s/%s",ios_host_bundle_virtual(),
                         !strncmp(member,"Payload/",8) ? member+8 : member);
            if (n >= 0 && (size_t)n < sizeof executable)
                result = ios_run_standalone64(image,text,text+entryoff,executable);
        }
        else if (path && ios_cache_open(&cache, path, 1))
            fprintf(stderr, "[ios] cannot load ARM64 dyld shared cache %s\n", path);
        else {
            char root_path[PATH_MAX];
            const char *root = ios_system_file64("LUNARIA_IOS_ROOT", ".", root_path);
            if (root) ios_root_fd = open(root, O_DIRECTORY | O_RDONLY | O_CLOEXEC);
            int tree_fd = openat(ios_root_fd, "DeviceTree", O_RDONLY | O_CLOEXEC);
            if (tree_fd >= 0) {
                struct stat st;
                if (!fstat(tree_fd, &st) && st.st_size > 0 && st.st_size <= UINT32_MAX) {
                    void *data = mmap(NULL, st.st_size, PROT_READ, MAP_PRIVATE, tree_fd, 0);
                    if (data != MAP_FAILED) { ios_tree = data; ios_tree_size = st.st_size; }
                }
                close(tree_fd);
            }
            char executable[PATH_MAX];
            int n = member[0] == '/' ? snprintf(executable,sizeof executable,"%s",member) :
                    snprintf(executable, sizeof executable, "%s/%s", ios_host_bundle_virtual(),
                             !strncmp(member, "Payload/", 8) ? member+8 : member);
            if (n >= 0 && (size_t)n < sizeof executable) {
                char host[PATH_MAX];
                ios_images64[0] = (struct ios_process_image64){
                    image, 0, executable, ios_host_path(executable, host, sizeof host)
                };
                ios_cache64 = &cache;
                ios_stub_install(&cache);
                result = ios_start_dyld64(dyld, text, executable);
                ios_cache64 = NULL;
                ios_images64[0].header = NULL;
            }
            if (ios_tree) { munmap((void *)ios_tree, ios_tree_size); ios_tree = NULL; }
            if (ios_root_fd >= 0) { close(ios_root_fd); ios_root_fd = -1; }
        }
        if (cache.bytes) {
            for (unsigned i = 0; i < cache.wide_mappings; i++) {
                const uint8_t *m = cache.bytes + read_le32(cache.bytes+16) + (size_t)i*32;
                ios_vm_unmap64(read_le64(m), read_le64(m+8));
            }
            munmap(cache.bytes, cache.size);
        }
        free(cache.exports);
    }
    for (size_t at = 32; at < pos; at += read_le32(image + at + 4)) {
        const uint8_t *cmd = image + at;
        if (read_le32(cmd) == 0x19 && read_le64(cmd + 24) && read_le64(cmd + 32))
            ios_vm_unmap64(read_le64(cmd + 24), read_le64(cmd + 32));
    }
    return result;
}

static void ios_init_standard_fds(void)
{
    for (int i = 0; i < 3; i++) {
        int fd = fcntl(i, F_DUPFD_CLOEXEC, 3);
        if (fd >= 0) ios_fds[i] = fd + 1;
    }
}

/* XPC executables have their own dyld, Mach namespace and address space. */
int luna_ios_launch_service(const char *path, int connected)
{
    if (!path || path[0] != '/') return EXIT_FAILURE;
    const char *slash = strrchr(path,'/');
    if (!slash[1]) return EXIT_FAILURE;
    int bundle = strstr(path,"/XPCServices/") && slash-path >= 4 && !memcmp(slash-4,".xpc",4);
#ifdef __linux__
    if (connected) {
        int type = 0;
        socklen_t n = sizeof type;
        if (getsockopt(3,SOL_SOCKET,SO_TYPE,&type,&n) || type != SOCK_SEQPACKET ||
            fcntl(3,F_SETFD,FD_CLOEXEC)) return EXIT_FAILURE;
        ios_service_socket = 3;
    }
#endif
    char system_path[PATH_MAX];
    const char *root = ios_system_file64("LUNARIA_IOS_ROOT",".",system_path);
    if (!root) return EXIT_FAILURE;
    int dir = open(root,O_DIRECTORY | O_RDONLY | O_CLOEXEC);
    if (dir < 0) return EXIT_FAILURE;
    if (!bundle) {
        ios_root_fd = dir;
        int registered = !ios_load_services(path);
        ios_root_fd = -1;
        if (!registered) { close(dir); return EXIT_FAILURE; }
    }
    int fd = ios_open_in_root(dir,path,O_RDONLY);
    close(dir);
    if (fd < 0) return EXIT_FAILURE;
    struct stat st;
    int result = EXIT_FAILURE;
    if (!fstat(fd,&st) && S_ISREG(st.st_mode) && st.st_size > 0) {
        void *map = mmap(NULL,st.st_size,PROT_READ,MAP_PRIVATE,fd,0);
        if (map != MAP_FAILED) {
            size_t size = 0;
            const uint8_t *image = ios_arm64_slice(map,st.st_size,&size);
            if (image) {
                ios_init_standard_fds();
                ios_main_member = path;
                snprintf(ios_proc_comm,sizeof ios_proc_comm,"%s",slash+1);
                result = ios_launch_arm64(image,size,path);
                if (ios_sandbox.data) {
                    munmap((void *)ios_sandbox.data,ios_sandbox.size);
                    memset(&ios_sandbox,0,sizeof ios_sandbox);
                }
                ios_main_member = NULL;
            }
            munmap(map,st.st_size);
        }
    }
    close(fd);
    return result;
}

int luna_ios_launch(const char *path)
{
    int result = EXIT_FAILURE;
    struct zip *archive = luna_archive_open(path);
    if (!archive) return EXIT_FAILURE;
    ios_init_standard_fds();
    const char *manifest = NULL;
    size_t manifest_index = 0;
    for (size_t i = 0; ; i++) {
        const char *name = luna_archive_name(archive, i);
        if (!name) break;
        if (strncmp(name, "Payload/", 8)) continue;
        const char *slash = strchr(name + 8, '/');
        if (slash && slash - name > 12 && !memcmp(slash - 4, ".app", 4) &&
            luna_streq(slash, "/Info.plist")) {
            if (manifest) { manifest = NULL; break; }
            manifest = name;
            manifest_index = i;
        }
    }
    size_t size = 0;
    unsigned char *data = manifest ? luna_archive_read_at(archive, manifest_index, &size) : NULL;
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
        ios_uikit_set_bundle(dir, doc);
    }
    if (!name || !*name || strchr((const char *)name, '/')) {
        fprintf(stderr, "[ios] cannot resolve CFBundleExecutable\n");
    } else {
        size_t prefix = strlen(manifest) - strlen("Info.plist");
        char *member = malloc(prefix + strlen((const char *)name) + 1);
        if (member) {
            memcpy(member, manifest, prefix);
            strcpy(member + prefix, (const char *)name);
            data = ios_convert_member(luna_archive_read(archive, member, &size), &size);
            snprintf(ios_proc_comm, sizeof ios_proc_comm, "%s", name);
            uint32_t entry;
            size_t wide_size = 0;
            const uint8_t *wide = ios_arm64_slice(data, size, &wide_size);
            int unpack_failed = (wide || !getenv("LUNARIA_IOS_SHARED_CACHE")) &&
                ios_host_unpack(archive, identifier, member, data, size);
            luna_archive_close(archive);
            archive = NULL;
            if (unpack_failed) {
                fprintf(stderr, "[ios] cannot unpack the app bundle\n");
            } else if (wide) {
                ios_entitlements = NULL;
                ios_main_manifest = doc;
                ios_main_member = member;
                result = ios_launch_arm64(wide, wide_size, member);
                plist_free(ios_shared_preference_writes);
                ios_shared_preference_writes = NULL;
                ios_main_member = NULL;
                ios_main_manifest = NULL;
                ios_entitlements = NULL;
            } else if (data && !arm_exec_a32_image_init(ios_svc) && !ios_map_commpage() &&
                !ios_macho_map_main(data, size, arm_exec_a32_image_segment, member, &entry)) {
                size_t offset, length;
                ios_macho_armv7(data, size, &offset, &length);
                memset(ios_main_uuid, 0, sizeof ios_main_uuid);
                const uint8_t *image = data + offset;
                for (size_t pos = 28; pos < 28u + (uint64_t)read_le32(image+20);
                     pos += read_le32(image+pos+4)) {
                    if (read_le32(image+pos) == 0x1b)
                        memcpy(ios_main_uuid, image+pos+8, sizeof ios_main_uuid);
                }
                main_image32 = image;
                main_length32 = length;
                size_t path_len = strlen(ios_host_bundle_virtual()) + strlen(member + 7) + 1;
                main_path32 = ios_host_data_alloc(path_len);
                snprintf(arm_exec_a32_host_ptr(main_path32), path_len, "%s%s", ios_host_bundle_virtual(), member + 7);
                ios_process_uniqueid++;
                fprintf(stderr, "[ios] mapped %s, entry %#x\n", member, entry);
                struct ios_cache cache = {0};
                const char *root = getenv("LUNARIA_IOS_ROOT");
                if (root) ios_root_fd = open(root, O_DIRECTORY | O_RDONLY | O_CLOEXEC);
                const char *cache_path = getenv("LUNARIA_IOS_SHARED_CACHE");
                if (root && ios_install_data_container((const char *)identifier))
                    fprintf(stderr, "[ios] cannot prepare app data container\n");
                else if (cache_path && ios_cache_open(&cache, cache_path, 0))
                    fprintf(stderr, "[ios] cannot load ARMv7 dyld shared cache %s\n", cache_path);
                else if (getenv("LUNARIA_IOS_DYLD"))
                    result = ios_start_dyld(getenv("LUNARIA_IOS_DYLD"), data + offset, member);
                else if (!ios_bind_image(data + offset, cache.head, 0))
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
        if (ios_ports[i].backing_fd_plus_one) close(ios_ports[i].backing_fd_plus_one-1);
        while (ios_ports[i].surfaces) {
            struct ios_surface *surface = ios_ports[i].surfaces;
            ios_ports[i].surfaces = surface->next;
            free(surface);
        }
        while (ios_ports[i].buffers) {
            struct ios_gpu_buffer *next = ios_ports[i].buffers->next;
            struct ios_gpu_buffer *buffer = ios_ports[i].buffers;
            while (buffer && !--buffer->references) {
                struct ios_gpu_buffer *parent = buffer->parent;
                free(buffer);
                buffer = parent;
            }
            ios_ports[i].buffers = next;
        }
        free(ios_ports[i].ui_app_bundle_path);
        plist_free(ios_ports[i].scene_settings);
        plist_free(ios_ports[i].scene_other_settings);
        free(ios_ports[i].render_scene);
        plist_free(ios_ports[i].render_options);
        plist_free(ios_ports[i].hid_attributes);
        plist_free(ios_ports[i].hid_properties);
        plist_free(ios_ports[i].hid_matches);
        free(ios_ports[i].voucher_data);
        while (ios_ports[i].first) {
            struct ios_queued_message *m = ios_ports[i].first;
            ios_ports[i].first = m->next;
            free(m);
        }
        ios_ports[i].last = NULL;
        ios_ports[i].queued = 0;
        while (ios_ports[i].overrides) {
            struct ios_qos_override *o = ios_ports[i].overrides;
            ios_ports[i].overrides = o->next;
            free(o);
        }
        while (ios_ports[i].members) {
            struct ios_port_member *member = ios_ports[i].members;
            ios_ports[i].members = member->next;
            free(member);
        }
    }
    while (ios_mutex_events) {
        struct ios_mutex_event *next = ios_mutex_events->next;
        free(ios_mutex_events);
        ios_mutex_events = next;
    }
    while (ios_rw_releases) {
        struct ios_rw_release *next = ios_rw_releases->next;
        free(ios_rw_releases);
        ios_rw_releases = next;
    }
    ios_power_service = ios_next_assertion = 0;
    memset(ios_idle_assertions,0,sizeof ios_idle_assertions);
    memset(ios_task_actions,0,sizeof ios_task_actions);
    free(ios_ports);
    ios_ports = NULL;
    ios_forget_purgeable(0, UINT64_MAX);
    ios_last_surface_id = 0;
    ios_accelerator_trace_page = 0;
    ios_port_count = ios_port_capacity = ios_debug_control_port = 0;
    while (ios_bootstrap_head) {
        struct ios_bootstrap_message *m = ios_bootstrap_head;
        ios_bootstrap_head = m->next;
        free(m);
    }
    ios_bootstrap_tail = &ios_bootstrap_head;
    ios_bootstrap_count = 0;
    while (ios_domain_images) {
        struct ios_bootstrap_message *m = ios_domain_images;
        ios_domain_images = m->next;
        free(m);
    }
    ios_next_timer = UINT64_MAX;
    ios_next_ulock = UINT64_MAX;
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
    memset(ios_sigactions, 0, sizeof ios_sigactions);
    ios_sigactions_set = 0;
    ios_audio_service = ios_commcenter_service = ios_containermanager_service = ios_profiled_service = 0;
    ios_systemapp_service = ios_workspace_service = ios_processinfo_service = ios_workspace_endpoint = ios_hid_service = ios_gestalt_service = ios_preferences_service = ios_notify_service = ios_display_service = ios_statusbar_service = ios_render_service = ios_mapdb_service = ios_usernotify_service = ios_identifier_service = ios_logd_service = 0;
    plist_free(ios_key_commands);
    ios_key_commands = NULL;
    ios_backboard_hid_service = 0;
    ios_domain_active = 0;
    ios_application_role = 0;
    memset(&ios_pthread, 0, sizeof ios_pthread);
#ifdef __linux__
    while (ios_links) {
        struct ios_service_link *link = ios_links;
        ios_links = link->next;
        ios_discard_routes(link,0,0);
        free(link->path);
        close(link->fd);
        if (link->child) {
            kill(link->child,SIGTERM);
            while (waitpid(link->child,NULL,0) < 0 && errno == EINTR) {}
        }
        free(link);
    }
#endif
    plist_free(ios_jobs);
    ios_jobs = NULL;
    plist_free(ios_daemon_paths);
    ios_daemon_paths = NULL;
    plist_free(ios_job_events);
    ios_job_events = NULL;
    plist_free(ios_daemon_ordinals);
    ios_daemon_ordinals = NULL;
    plist_free(ios_service_paths);
    ios_service_paths = NULL;
    plist_free(ios_process_services);
    ios_process_services = NULL;
    plist_free(ios_service_listeners);
    ios_service_listeners = NULL;
    plist_free(ios_services);
    ios_services = NULL;
    plist_free(doc);
    for (int i = 0; i < ios_nofile_default; i++) {
        if (ios_fds[i]) close(ios_fds[i]-1);
        ios_fds[i] = 0;
        ios_necp_close(i);
        ios_fd_guards[i] = (struct ios_fd_guard){0};
        ios_fd_cloexec[i] = 0;
    }
    if (archive) luna_archive_close(archive);
    return result;
}

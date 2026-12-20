/* Host-implemented iOS user space; see ios_host.c. */
#ifndef IOS_HOST_H
#define IOS_HOST_H
#include <stdio.h>
#include <stdint.h>

/* A guest register as seen by a host-implemented function. */
#ifndef IOS_REG_DEFINED
#define IOS_REG_DEFINED
typedef uint64_t ios_reg;
#endif

#ifndef IOS_VA_DEFINED
#define IOS_VA_DEFINED
typedef uint64_t ios_va;                    /* a guest address */
#endif

/* SVC immediates at or above this value are stubs of host-implemented imports. */
#define IOS_HOST_SVC 0x100000u

/* Bind an import: returns 1 and a guest address (stub or data cell), 0 on failure. */
int ios_host_resolve(const char *symbol, ios_va *address);
/* Run the stub's handler on the guest registers; nonzero stops the process. */
int ios_host_svc(uint32_t immediate, uint32_t *regs);
void ios_host64_init(void);
int ios_gles_snapshot_ppm(const char *path, int w, int h, unsigned int fbo);
void ios_gles_init(void);                      /* OpenGL ES and EGL on the host's GL (ios_gles.c) */
int ios_gles_owns(const char *symbol);         /* whether the host serves this GL or EGL import in place of the guest's */                   /* register the handlers only a 64-bit guest needs */
int ios_host_svc64(uint64_t *x);               /* x17 = slot; returns 0 to resume, -1 to stop */
#include <stddef.h>
#include <string.h>

extern int ios_guest64;
/* Floating-point results of a 64-bit guest travel in v0; the trap handler delivers them after the call. */
extern uint64_t ios_fp_result;
extern int ios_fp_result_set;
/* ARMv7 soft-float returns a double in r0:r1; AAPCS64 in d0. */
static inline void ios_ret_double(ios_reg *r, double d)
{
    uint64_t bits;
    memcpy(&bits, &d, 8);
    if (ios_guest64) { ios_fp_result = bits; ios_fp_result_set = 1; return; }
    r[0] = (uint32_t)bits;
    r[1] = (uint32_t)(bits >> 32);
}
static inline void ios_ret_float(ios_reg *r, float f)
{
    uint32_t bits;
    memcpy(&bits, &f, 4);
    if (ios_guest64) { ios_fp_result = bits; ios_fp_result_set = 1; return; }
    r[0] = bits;
}
/* A homogeneous floating-point aggregate (CGPoint, CGSize, CGRect, ...) of up to four doubles comes back in v0-v3
 * for a 64-bit guest. */
extern void arm_exec_a64_trap_set_vector(unsigned, uint64_t, uint64_t);
static inline void ios_ret_hfa(const double *d, unsigned n)
{
    for (unsigned i = 0; i < n && i < 4; i++) {
        uint64_t bits;
        memcpy(&bits, &d[i], 8);
        if (i == 0) { ios_fp_result = bits; ios_fp_result_set = 1; }
        else arm_exec_a64_trap_set_vector(i, bits, 0);
    }
}
/* The n-th floating-point argument (counting only floating-point ones) of a 64-bit guest call; for a 32-bit
 * guest, `core` is the first of the core registers that carry it. */
uint64_t ios_fp_arg_bits(unsigned n);
unsigned ios_host_stub_index(void); /* Index within the registration batch, or UINT16_MAX. */
const char *ios_host_stub_symbol(void);        /* the import the running handler was called through */
static inline double ios_arg_double(const ios_reg *r, unsigned n, unsigned core)
{
    uint64_t bits = ios_guest64 ? ios_fp_arg_bits(n) : ((uint64_t)(uint32_t)r[core + 1] << 32 | (uint32_t)r[core]);
    double d;
    memcpy(&d, &bits, 8);
    return d;
}
static inline float ios_arg_float(const ios_reg *r, unsigned n, unsigned core)
{
    uint32_t bits = ios_guest64 ? (uint32_t)ios_fp_arg_bits(n) : (uint32_t)r[core];
    float f;
    memcpy(&f, &bits, 4);
    return f;
}


/* Guest memory, whatever the guest's word size.  A 32-bit guest lives in the emulator's flat 32-bit arena; a
 * 64-bit guest's address is the host's own, so a host pointer needs no translation. */
extern int ios_guest64;
void *ios_gp(ios_va va);
uint32_t ios_rd32(ios_va va);
void ios_wr32(ios_va va, uint32_t value);
ios_va ios_rdp(ios_va va);                 /* a pointer-sized field */
void ios_wrp(ios_va va, ios_va value);
ios_va ios_malloc(uint64_t size);
ios_va ios_calloc(uint64_t size);
void ios_layer_drawable_size(ios_va layer, unsigned *w, unsigned *h);   /* a CAMetalLayer's size in pixels */
void ios_tls_register(const uint8_t *header, uint64_t slide);   /* a 64-bit image's thread-local template */
ios_va ios_realloc(ios_va p, uint64_t size);
void ios_free(ios_va p);
ios_va ios_strdup(const char *s);
uint64_t ios_usable_size(ios_va p);
/* Call guest code from a host function, nested on the current thread. */
ios_va ios_call(ios_va fn, ios_va a, ios_va b, ios_va c, ios_va d, const ios_va *stack, int nstack);
void ios_host_grant_file(const char *path);       /* the sandbox may read this host file (a picked document) */
ios_va ios_call_double(ios_va fn, ios_va a, ios_va b, double d);   /* fn(a, b, d) with d a CGFloat (64-bit guest) */

/* The i-th integer argument of a host call: registers first, then the stack, for either guest word size. */
static inline ios_va ios_arg(const ios_reg *r, unsigned i)
{
    unsigned regs = ios_guest64 ? 8 : 4;
    return i < regs ? r[i] : ios_rdp(r[13] + (ios_guest64 ? 8u : 4u) * (i - regs));
}

typedef void (*ios_host_fn_t)(ios_reg *r);
void ios_cxx_init(void);
void ios_host_block_methods(void);          /* the block classes' copy/retain/release */
int ios_host_format(char *out, size_t cap, const char *fmt, const ios_reg *r, ios_va first);
int ios_host_vformat(char *out, size_t cap, const char *fmt, ios_va ap);
void ios_host_set_object_formatter(int (*fn)(ios_va, char *, size_t));
void ios_host_add_functions(const char *const *names, const void *fns, size_t count);
void ios_host_set_dirs(const char *bundle, const char *data);
uint32_t ios_task_self_port(void);
int ios_write_file(const char *path,const void *bytes,size_t size,int atomic);
int ios_volume_attributes(const char *path, uint64_t values[5]);
int ios_remove_item(const char *path);
int ios_host_absolute(const char *name, char path[1024]);
void ios_host_set_errno(int value);
const char *ios_host_path(const char *guest, char *out, size_t cap);
const char *ios_host_bundle_virtual(void);
const char *ios_host_data_virtual(void);
ios_va ios_host_make_stub(ios_host_fn_t fn);
ios_va ios_host_native_stub(const char *symbol);
void ios_host_set_string_maker(ios_va (*fn)(const char *));
int ios_host_stopped(void);
ios_va ios_dispatch_next(void);
ios_va ios_host_runner_code(ios_host_fn_t next);
int ios_host_runner_thread(ios_host_fn_t next);

/* Host Foundation helpers shared with the other iOS host modules. */
void ios_foundation_init(void);
char *ns_utf8(ios_va string);            /* malloc'd UTF-8 copy */
ios_va ns_string(const char *utf8);      /* autoreleased NSString */
ios_va ns_array(void);                   /* autoreleased NSMutableArray */
void ns_array_add(ios_va array, ios_va object);
ios_va ns_array_count(ios_va array);
ios_va ns_array_at(ios_va array, ios_va index);
ios_va ns_dict(void);                    /* autoreleased NSMutableDictionary */
void ns_dict_set(ios_va dict, ios_va key, ios_va value);
ios_va ns_dict_get(ios_va dict, ios_va key);
ios_va ns_number_double(double value);   /* autoreleased NSNumber */
ios_va ns_number_int(int64_t value);     /* autoreleased NSNumber */
int ns_is_string(ios_va object);
ios_va ns_data(const void *bytes, uint32_t length);   /* autoreleased NSData */
ios_va ns_data_read(FILE *file, uint64_t length);  /* UINT64_MAX reads to EOF */
const uint8_t *ns_data_bytes(ios_va data, uint32_t *length);
ios_va ns_set(void);                      /* autoreleased NSMutableSet */
void ns_set_add(ios_va set, ios_va object);
ios_va ns_file_url(const char *path, int directory);   /* autoreleased file NSURL */

/* libplist 2.3+ API on top of older libplist (Ubuntu 22.04 ships 2.2.0).
 *
 * The iOS host code is written against libplist 2.3+: PLIST_INT, plist_new_int,
 * plist_get_int_val, plist_mem_free, plist_err_t returns and
 * plist_read_from_file / four-argument plist_from_memory.  libplist 2.2.0 has
 * none of these (integers are PLIST_UINT, and the parsers and writers return
 * void), so when the Makefile probe finds an old library it defines
 * LUNARIA_LEGACY_PLIST and this header maps the new calls onto the old ones.
 * With a current libplist it only includes <plist/plist.h>. */

#include <plist/plist.h>

#ifdef LUNARIA_LEGACY_PLIST

#include <stdint.h>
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

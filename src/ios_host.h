/* Host-implemented iOS user space; see ios_host.c. */
#ifndef IOS_HOST_H
#define IOS_HOST_H
#include <stdint.h>

/* SVC immediates at or above this value are stubs of host-implemented imports. */
#define IOS_HOST_SVC 0x100000u

/* Bind an import: returns 1 and a guest address (stub or data cell), 0 on failure. */
int ios_host_resolve(const char *symbol, uint32_t *address);
/* Run the stub's handler on the guest registers; nonzero stops the process. */
int ios_host_svc(uint32_t immediate, uint32_t *regs);
#include <stddef.h>
typedef void (*ios_host_fn_t)(uint32_t *r);
void ios_cxx_init(void);
int ios_host_format(char *out, size_t cap, const char *fmt, const uint32_t *r, uint32_t first);
int ios_host_vformat(char *out, size_t cap, const char *fmt, uint32_t ap);
void ios_host_set_object_formatter(int (*fn)(uint32_t, char *, size_t));
void ios_host_add_functions(const char *const *names, const void *fns, size_t count);
void ios_host_set_dirs(const char *bundle, const char *data);
const char *ios_host_path(const char *guest, char *out, size_t cap);
const char *ios_host_bundle_virtual(void);
const char *ios_host_data_virtual(void);
uint32_t ios_host_make_stub(ios_host_fn_t fn);
uint32_t ios_host_native_stub(const char *symbol);
void ios_host_set_string_maker(uint32_t (*fn)(const char *));
int ios_host_stopped(void);
uint32_t ios_host_runner_code(ios_host_fn_t next);
int ios_host_runner_thread(ios_host_fn_t next);
#endif

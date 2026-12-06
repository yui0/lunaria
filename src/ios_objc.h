/* Host Objective-C runtime for the iOS ARMv7 guest; see ios_objc.c. */
#ifndef IOS_OBJC_H
#define IOS_OBJC_H
#include <stdint.h>
#include <stddef.h>

#ifndef IOS_REG_DEFINED
#define IOS_REG_DEFINED
typedef uint64_t ios_reg;
#endif

typedef void (*ios_host_fn)(ios_reg *r);

/* A host-implemented method: cls "NSObject", sel "+alloc" (class) or "init" (instance).
 * The handler gets r[0]=self, r[1]=_cmd, r[2..3] and the stack as for a C call;
 * a struct-returning method gets the result pointer in r[12] and shifted arguments. */
struct ios_method {
    const char *cls;
    const char *sel;
    ios_host_fn fn;
};
void ios_objc_add_methods(const struct ios_method *list, size_t count);

/* Imports: class/metaclass cells and the objc_* functions. */
uint32_t ios_objc_class_cell(const char *name, int meta);
ios_host_fn ios_objc_function(const char *name);

/* Register the app's classes and categories from its __objc_classlist/__objc_catlist. */
int ios_objc_load(uint32_t classlist, uint32_t classes, uint32_t catlist, uint32_t cats);

/* Objects. */
uint32_t ios_objc_class(const char *name);                 /* guest class address, 0 if unknown */
uint32_t ios_objc_new_object(uint32_t cls, uint32_t extra);/* zeroed, retain count 1 */
uint32_t ios_objc_retain(uint32_t obj);
void ios_objc_release(ios_reg *r, uint32_t obj);           /* may tail-call a guest dealloc */
uint32_t ios_objc_autorelease(uint32_t obj);
uint32_t ios_objc_sel(const char *name);                   /* guest address of a selector string */
const char *ios_objc_class_name(uint32_t cls);
uint32_t ios_objc_isa(uint32_t obj);
int ios_objc_is_kind_of(uint32_t obj, const char *cls);

/* Send a message from the host (nested guest call when the method is guest code). */
uint32_t ios_objc_send(uint32_t obj, const char *sel, uint32_t a, uint32_t b, uint32_t c);

int ios_objc_responds(uint32_t cls, uint32_t sel);          /* sel: guest SEL pointer */
uint32_t ios_objc_send_sel(uint32_t obj, uint32_t sel, uint32_t a, uint32_t b);
void ios_objc_set_instance_size(const char *cls, uint32_t size);
void ios_objc_autorelease_raw(uint32_t guest_buffer);       /* freed with the pool */

void ios_objc_core_methods(void);

uint32_t ios_objc_imp(uint32_t obj, uint32_t sel);          /* guest IMP or 0 */
int ios_objc_failed(void);                                 /* a message reached no method */

/* Provided by ios_host.c. */
void ios_host_jump(uint32_t pc);
uint32_t ios_host_make_stub(ios_host_fn fn);
uint32_t ios_host_data_alloc(uint32_t size);
#endif

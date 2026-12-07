/* Host Objective-C runtime for the iOS ARMv7 guest; see ios_objc.c. */
#ifndef IOS_OBJC_H
#define IOS_OBJC_H
#include <stdint.h>
#include <stddef.h>

#ifndef IOS_REG_DEFINED
#define IOS_REG_DEFINED
typedef uint64_t ios_reg;
#endif
#ifndef IOS_VA_DEFINED
#define IOS_VA_DEFINED
typedef uint64_t ios_va;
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
ios_va ios_objc_class_cell(const char *name, int meta);
ios_host_fn ios_objc_function(const char *name);

/* Register the app's classes and categories from its __objc_classlist/__objc_catlist. */
int ios_objc_load(ios_va classlist, ios_va classes, ios_va catlist, ios_va cats);

/* Objects. */
ios_va ios_objc_class(const char *name);                 /* guest class address, 0 if unknown */
void ios_objc_cxx_destruct(ios_va obj);          /* run the class chain's C++ ivar destructors */
ios_va ios_objc_new_object(ios_va cls, ios_va extra);/* zeroed, retain count 1 */
ios_va ios_objc_retain(ios_va obj);
void ios_objc_release(ios_reg *r, ios_va obj);           /* may tail-call a guest dealloc */
ios_va ios_objc_autorelease(ios_va obj);
ios_va ios_objc_sel(const char *name);                   /* guest address of a selector string */
const char *ios_objc_class_name(ios_va cls);
ios_va ios_objc_isa(ios_va obj);
int ios_objc_is_kind_of(ios_va obj, const char *cls);
int ios_objc_class_inherits(ios_va cls, ios_va of);

/* Send a message from the host (nested guest call when the method is guest code). */
ios_va ios_objc_send(ios_va obj, const char *sel, ios_va a, ios_va b, ios_va c);

int ios_objc_responds(ios_va cls, ios_va sel);          /* sel: guest SEL pointer */
ios_va ios_objc_send_sel(ios_va obj, ios_va sel, ios_va a, ios_va b);
void ios_objc_set_instance_size(const char *cls, uint32_t size);
void ios_objc_autorelease_raw(ios_va guest_buffer);       /* freed with the pool */

void ios_objc_core_methods(void);

ios_va ios_objc_imp(ios_va obj, ios_va sel);          /* guest IMP or 0 */
int ios_objc_failed(void);                                 /* a message reached no method */

/* Provided by ios_host.c. */
void ios_host_jump(ios_va pc);
ios_va ios_host_make_stub(ios_host_fn fn);
ios_va ios_host_data_alloc(uint32_t size);
#endif

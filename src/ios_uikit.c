/*
 * Copyright © 2026 Yuichiro Nakada / Project Lunaria
 *
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/.
 */

/*
 * Host UIKit: the application object and its run loop, screen/device
 * queries, a minimal view hierarchy, and the Foundation singletons an app
 * asks for at launch (bundle, defaults, notifications, timers).
 *
 * View state lives in the guest object itself, after the isa, so an app
 * subclass (whose ivars the runtime slides past the host class's size) and
 * the host agree on one object.
 */

#define _GNU_SOURCE
#include <stdint.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/stat.h>
#include <math.h>

#include "ios_host.h"
#include "ios_objc.h"
#include <glib.h>
void ios_audio_init(void);
void ios_audio_pump(void);


static inline const char *gstr(ios_va va) { return va ? (const char *)ios_gp(va) : ""; }
static inline void *gp(ios_va va) { return ios_gp(va); }

static ios_va interface_orientation = 1;
ios_va ios_uikit_orientation(void) { return interface_orientation; }
#define SCREEN_W (interface_orientation >= 3 ? 512.0f : 288.0f)
#define SCREEN_H (interface_orientation >= 3 ? 288.0f : 512.0f)
#define SCREEN_SCALE 2.0f

static float fval(ios_va bits) { float f; memcpy(&f, &bits, 4); return f; }
static ios_va fbits(float f) { ios_va u; memcpy(&u, &f, 4); return u; }
static void put_rect(ios_va at, float x, float y, float w, float h)
{
    ios_wr32(at, fbits(x)); ios_wr32(at + 4, fbits(y));
    ios_wr32(at + 8, fbits(w)); ios_wr32(at + 12, fbits(h));
}
static void ret_float(ios_reg *r, float f) { r[0] = fbits(f); }
struct cgrect { double x, y, w, h; };
static double cg_arg(const ios_reg *r, unsigned fp, unsigned core)       /* the fp-th floating-point argument */
{
    return ios_guest64 ? ios_arg_double(r, fp, 0) : (double)fval(r[core]);
}
static void rect_arg(const ios_reg *r, struct cgrect *rc)                  /* a CGRect that follows self and _cmd */
{
    if (ios_guest64) {
        rc->x = ios_arg_double(r, 0, 0); rc->y = ios_arg_double(r, 1, 0);
        rc->w = ios_arg_double(r, 2, 0); rc->h = ios_arg_double(r, 3, 0);
    } else {
        rc->x = fval(r[2]); rc->y = fval(r[3]);
        rc->w = fval(ios_rd32(r[13])); rc->h = fval(ios_rd32(r[13] + 4));
    }
}
static void rect_ret(ios_reg *r, double x, double y, double w, double h)
{
    if (ios_guest64) { const double d[4] = { x, y, w, h }; ios_ret_hfa(d, 4); return; }
    put_rect(r[12], (float)x, (float)y, (float)w, (float)h);
}
static void pair_ret(ios_reg *r, double a, double b)                        /* CGPoint / CGSize */
{
    if (ios_guest64) { const double d[2] = { a, b }; ios_ret_hfa(d, 2); return; }
    r[0] = fbits((float)a); r[1] = fbits((float)b);
}
static void cg_ret(ios_reg *r, double v)
{
    if (ios_guest64) ios_ret_double(r, v); else r[0] = fbits((float)v);
}
#define STATE_AT 8u                                   /* host state follows the isa, 8-aligned for either word size */


static void nop(ios_reg *r) { (void)r; }
static void ret_self(ios_reg *r) { (void)r; }
static void ret_zero(ios_reg *r) { r[0] = 0; }
static void ret_one(ios_reg *r) { r[0] = 1; }

/* ---- objects with host state -------------------------------------------------- */

static ios_va singleton(ios_va *slot, const char *cls)
{
    if (!*slot) *slot = ios_objc_new_object(ios_objc_class(cls), 0);
    return *slot;
}


/* ---- calls into the app run on the main guest thread --------------------------------------------------------------
 * Host code queues them; the main thread's runner executes them natively, so a callback that blocks lets every
 * other guest thread run. */
struct pending { ios_va fn, a0, a1, a2, a3, ticket; };
static struct pending *calls;
static size_t call_head, call_tail, call_cap;
static ios_va call_desc;
static int quit_requested;

/* Logical positions also mark application activation. Only the storage
 * wraps, so enqueuing callbacks cannot move the activation boundary. */
static int grow_calls(void)
{
    size_t cap = call_cap ? call_cap * 2 : 8;
    if (cap > SIZE_MAX / sizeof *calls) return 0;
    struct pending *next = malloc(cap * sizeof *next);
    if (!next) return 0;
    for (size_t i = call_head; i != call_tail; ++i)
        next[i & (cap - 1)] = calls[i & (call_cap - 1)];
    free(calls);
    calls = next;
    call_cap = cap;
    return 1;
}

static inline struct pending *defer_call(ios_va fn, ios_va a0, ios_va a1, ios_va a2, ios_va a3)
{
    if (call_tail - call_head == call_cap && !grow_calls()) {
        quit_requested = 1;
        return NULL;
    }
    struct pending *call = &calls[call_tail++ & (call_cap - 1)];
    *call = (struct pending){fn, a0, a1, a2, a3, 0};
    return call;
}

static struct pending *take_call(void)
{
    if (call_head == call_tail) return NULL;
    return &calls[call_head++ & (call_cap - 1)];
}

/* Send a message: a guest method is queued for the main thread, a host method runs now. */
static void defer_send_sel(ios_va obj, ios_va sel, ios_va a, ios_va b)
{
    ios_va imp = ios_objc_imp(obj, sel);
    if (getenv("LUNARIA_TRACE_IOS_CALLS")) fprintf(stderr, "[defer] %s %s %s\n", ios_objc_class_name(ios_objc_isa(obj)), (const char *)gp(sel), imp ? "guest" : "host");
    if (imp) defer_call(imp, obj, sel, a, b);
    else ios_objc_send_sel(obj, sel, a, b);
}
static void defer_send(ios_va obj, const char *name, ios_va a, ios_va b)
{
    defer_send_sel(obj, ios_objc_sel(name), a, b);
}

extern ios_va arm_exec_a32_image_tid(void);
extern uint32_t arm_exec_a64_image_tid(void);
static ios_va current_tid(void) { return ios_guest64 ? arm_exec_a64_image_tid() - 1 : arm_exec_a32_image_tid(); }
static void thread_is_main(ios_reg *r) { r[0] = current_tid() == 0; }
/* One NSThread object (and thread dictionary) per guest thread. */
static struct { ios_va object, dictionary, name; } threads[64];
static void thread_current(ios_reg *r)
{
    ios_va tid = current_tid() & 63;
    if (!threads[tid].object) {
        threads[tid].object = ios_objc_new_object(ios_objc_class("NSThread"), 0);
        threads[tid].dictionary = ios_objc_retain(ns_dict());
    }
    r[0] = threads[tid].object;
}
static void thread_main(ios_reg *r)
{
    ios_va keep = current_tid();
    (void)keep;
    ios_va tid = 0;
    if (!threads[tid].object) {
        threads[tid].object = ios_objc_new_object(ios_objc_class("NSThread"), 0);
        threads[tid].dictionary = ios_objc_retain(ns_dict());
    }
    r[0] = threads[tid].object;
}
static void thread_dictionary(ios_reg *r)
{
    for (unsigned i = 0; i < 64; i++) if (threads[i].object == r[0]) { r[0] = threads[i].dictionary; return; }
    r[0] = 0;
}
static void thread_name(ios_reg *r)
{
    for (unsigned i = 0; i < 64; i++) if (threads[i].object == r[0]) { r[0] = threads[i].name; return; }
    r[0] = 0;
}
static void thread_set_name(ios_reg *r)
{
    for (unsigned i = 0; i < 64; i++) if (threads[i].object == r[0]) { threads[i].name = ios_objc_retain(r[2]); return; }
}
static void thread_is_main_instance(ios_reg *r) { r[0] = r[0] && r[0] == threads[0].object; }
static void thread_stack_size(ios_reg *r) { r[0] = 512 * 1024; }
static void thread_sleep(ios_reg *r)
{
    double seconds = ios_arg_double(r, 0, 2);
    if (seconds > 0) usleep((useconds_t)(seconds * 1e6));
}
static void thread_zero(ios_reg *r) { r[0] = 0; }
extern void arm_exec_a32_image_yield(void);
static ios_va next_ticket, completed_ticket, wait_stub;
static struct pending active_selector;

static void wait_for_selector(ios_reg *r)
{
    if ((int32_t)(completed_ticket - r[0]) < 0) {
        ios_host_jump(wait_stub);
        arm_exec_a32_image_yield();
    }
}
static void perform_on_main(ios_reg *r)
{
    static ios_va msg_send;
    if (!msg_send) ios_host_resolve("_objc_msgSend", &msg_send);
    int wait = (int8_t)ios_rd32(r[13]) != 0;
    if (!current_tid() && wait) {
        r[1] = r[2];
        r[2] = r[3];
        ios_host_jump(msg_send);
        return;
    }
    struct pending *call = defer_call(msg_send, r[0], r[2], r[3], 0);
    if (!call) return;
    call->a0 = ios_objc_retain(r[0]);
    call->a2 = ios_objc_retain(r[3]);
    if (!++next_ticket) ++next_ticket;
    call->ticket = next_ticket;
    if (wait) {
        if (!wait_stub) wait_stub = ios_host_make_stub(wait_for_selector);
        r[0] = next_ticket;
        wait_for_selector(r);
    }
}

/* ---- UIApplication --------------------------------------------------------------- */

static ios_va the_app, the_delegate, the_window;
static int application_state = 1;
static size_t activation_index;
static void app_state(ios_reg *r) { r[0] = application_state; }
static int supports_shake_to_edit = 1;
static void app_set_shake_to_edit(ios_reg *r) { supports_shake_to_edit = (int8_t)r[2] != 0; }
static void app_shake_to_edit(ios_reg *r) { r[0] = supports_shake_to_edit; }

static void app_shared(ios_reg *r) { r[0] = singleton(&the_app, "UIApplication"); }
static void app_setDelegate(ios_reg *r) { the_delegate = r[2]; }
static void app_delegate(ios_reg *r) { r[0] = the_delegate; }
static void app_keyWindow(ios_reg *r) { r[0] = the_window; }
static ios_va bar_style, bar_hidden;
static void app_set_bar_style(ios_reg *r) { bar_style = r[2]; }
static void app_bar_style(ios_reg *r) { r[0] = bar_style; }
static void app_set_bar_hidden(ios_reg *r) { bar_hidden = (int8_t)r[2] != 0; }
static void app_bar_hidden(ios_reg *r) { r[0] = bar_hidden; }
static void app_orientation(ios_reg *r) { r[0] = interface_orientation; }
extern void lunaria_activity_apply_orientation(int);
static int host_orientation(void)
{
    static const int rotation[] = { 1, 1, 9, 0, 8 };
    return rotation[interface_orientation];
}
static void app_set_orientation(ios_reg *r)
{
    if (r[2] < 1 || r[2] > 4) return;
    interface_orientation = r[2];
    lunaria_activity_apply_orientation(host_orientation());
}

/* StoreKit's default payment queue has no pending transactions offline. */
static ios_va payment_queue;
static ios_va *payment_observers;
static size_t payment_observer_count;
static void payment_default(ios_reg *r) { r[0] = singleton(&payment_queue, "SKPaymentQueue"); }
static void payment_transactions(ios_reg *r) { r[0] = ns_array(); }
static void payment_add_observer(ios_reg *r)
{
    for (size_t i = 0; i < payment_observer_count; i++)
        if (payment_observers[i] == r[2]) return;
    ios_va *list = realloc(payment_observers, (payment_observer_count + 1) * sizeof *list);
    if (!list) return;
    payment_observers = list;
    payment_observers[payment_observer_count++] = r[2];
}
static void payment_remove_observer(ios_reg *r)
{
    for (size_t i = 0; i < payment_observer_count; i++) {
        if (payment_observers[i] == r[2]) {
            payment_observers[i] = payment_observers[--payment_observer_count];
            return;
        }
    }
}

/* ---- UIScreen, UIDevice, UILocale ---------------------------------------------------- */

/* UIEdgeInsets: a rectangular screen has no sensor housing or home indicator to avoid. */
static void insets_zero(ios_reg *r)
{
    if (ios_guest64) { static const double zero[4]; ios_ret_hfa(zero, 4); }
    else { ios_wr32(r[0], 0); ios_wr32(r[0] + 4, 0); ios_wr32(r[0] + 8, 0); ios_wr32(r[0] + 12, 0); }
}
/* The one screen: a light, regular-width display at the screen scale. */
static void trait_collection(ios_reg *r)
{
    static ios_va traits;
    r[0] = singleton(&traits, "UITraitCollection");
}
static void trait_scale(ios_reg *r) { cg_ret(r, SCREEN_SCALE); }
static void trait_light(ios_reg *r) { r[0] = 1; }       /* UIUserInterfaceStyleLight, UIDisplayGamutSRGB */
static void trait_regular(ios_reg *r) { r[0] = 2; }     /* UIUserInterfaceSizeClassRegular */
static void trait_compact(ios_reg *r) { r[0] = 1; }     /* UIUserInterfaceSizeClassCompact */
static void accelerometer_shared(ios_reg *r)
{
    static ios_va accelerometer;
    r[0] = singleton(&accelerometer, "UIAccelerometer");
}
static void screen_max_fps(ios_reg *r) { r[0] = 60; }
static void screen_main(ios_reg *r)
{
    static ios_va screen;
    r[0] = singleton(&screen, "UIScreen");
}
static void screen_bounds(ios_reg *r) { rect_ret(r, 0, 0, SCREEN_W, SCREEN_H); }
static void screen_scale(ios_reg *r) { cg_ret(r, SCREEN_SCALE); }
/* Core Motion exposes the sampling period as a double, even on armv7. */
static void motion_set_accel_interval(ios_reg *r)
{
    ios_wr32(r[0] + 4, r[2]);
    ios_wr32(r[0] + 8, r[3]);
}
static void motion_accel_interval(ios_reg *r)
{
    ios_va obj = r[0];
    r[0] = ios_rd32(obj + 4);
    r[1] = ios_rd32(obj + 8);
}
static void device_current(ios_reg *r)
{
    static ios_va device;
    r[0] = singleton(&device, "UIDevice");
}
static int battery_monitoring;
static void device_set_battery_monitoring(ios_reg *r) { battery_monitoring = (int8_t)r[2] != 0; }
static void device_battery_monitoring(ios_reg *r) { r[0] = battery_monitoring; }
/* No battery sensor is attached to the virtual device. */
static void device_battery_level(ios_reg *r) { ret_float(r, -1.0f); }
static void device_systemVersion(ios_reg *r) { r[0] = ns_string(ios_guest64 ? "15.0" : "10.3.3"); }
static void device_systemName(ios_reg *r) { r[0] = ns_string("iOS"); }
static void device_name(ios_reg *r) { r[0] = ns_string("iPhone"); }
static void device_model(ios_reg *r) { r[0] = ns_string("iPhone"); }
static void device_idiom(ios_reg *r) { r[0] = 0; }      /* UIUserInterfaceIdiomPhone */
static void str_compare_options(ios_reg *r)           /* compare:options: numeric version compare */
{
    char *a = ns_utf8(r[0]), *b = ns_utf8(r[2]);
    int c = 0;
    const char *pa = a, *pb = b;
    while (!c && (*pa || *pb)) {
        long x = strtol(pa, (char **)&pa, 10), y = strtol(pb, (char **)&pb, 10);
        c = x < y ? -1 : x > y;
        if (*pa == '.') pa++;
        if (*pb == '.') pb++;
    }
    free(a); free(b);
    r[0] = (ios_va)c;
}

/* ---- UIView / UIWindow / CALayer -------------------------------------------------------- */

/* CGFloat is a float for a 32-bit guest and a double for a 64-bit one.  The host keeps geometry as doubles in a
 * state block placed after the object's isa, so the guest's word size only matters where arguments and results
 * cross the call boundary. */
struct view_state {
    double x, y, w, h, scale;
    ios_va superview, layer, subviews;
    uint8_t flags, autoresizes;
    uint32_t mask;
    ios_va next_layout;
};
#define VS(v) ((struct view_state *)gp((v) + STATE_AT))
#define VIEW_SIZE (STATE_AT + sizeof(struct view_state))

static void view_alloc(ios_reg *r)
{
    r[0] = ios_objc_new_object(r[0], 0);
    struct view_state *s = VS(r[0]);
    s->scale = SCREEN_SCALE;                          /* a view draws at the screen's scale unless told otherwise */
    s->flags = 1;
    s->autoresizes = 1;
}
static void view_initWithFrame(ios_reg *r)
{
    struct cgrect rc;
    rect_arg(r, &rc);
    struct view_state *s = VS(r[0]);
    s->x = rc.x; s->y = rc.y; s->w = rc.w; s->h = rc.h;
}
static void view_init(ios_reg *r)
{
    struct view_state *s = VS(r[0]);
    s->x = s->y = 0; s->w = SCREEN_W; s->h = SCREEN_H;
}
static void view_frame(ios_reg *r) { struct view_state *s = VS(r[0]); rect_ret(r, s->x, s->y, s->w, s->h); }
static void view_bounds(ios_reg *r) { struct view_state *s = VS(r[0]); rect_ret(r, 0, 0, s->w, s->h); }
static void convert_origin(ios_va view, double sign, double *x, double *y)
{
    while (view && !ios_objc_is_kind_of(view, "UIWindow")) {
        *x += sign * VS(view)->x;
        *y += sign * VS(view)->y;
        view = VS(view)->superview;
    }
}
static void view_convertRect(ios_reg *r)
{
    struct cgrect rc;
    rect_arg(r, &rc);
    double sign = r[1] == ios_objc_sel("convertRect:toView:") ? 1 : -1;
    ios_va other = ios_guest64 ? r[2] : ios_rd32(r[13] + 8);
    convert_origin(r[0], sign, &rc.x, &rc.y);
    convert_origin(other, -sign, &rc.x, &rc.y);
    rect_ret(r, rc.x, rc.y, rc.w, rc.h);
}
static void resize_axis(double old, double size, ios_va mask, double *pos, double *extent)
{
    double delta = size - old;
    if (!mask || !delta) return;
    double lengths[3] = { *pos, *extent, old - *pos - *extent };
    double total = 0;
    int count = 0;
    for (int i = 0; i < 3; i++) {
        if (mask & (1u << i)) { total += lengths[i]; count++; }
    }
    if (mask & 1) *pos += delta * (total ? lengths[0] / total : 1.0 / count);
    if (mask & 2) *extent += delta * (total ? lengths[1] / total : 1.0 / count);
}
/* Circular FIFO: a queued view always has a successor, even when alone. */
static ios_va layout_tail;
static void queue_layout(ios_va view)
{
    if (!view) return;
    struct view_state *s = VS(view);
    if (s->next_layout) return;
    if (layout_tail) {
        struct view_state *tail = VS(layout_tail);
        s->next_layout = tail->next_layout;
        tail->next_layout = view;
    } else s->next_layout = view;
    layout_tail = ios_objc_retain(view);
}

static void resize_frame(ios_va view, double x, double y, double w, double h)
{
    struct view_state *s = VS(view);
    double old_w = s->w, old_h = s->h;
    s->x = x; s->y = y; s->w = w; s->h = h;
    if (old_w == w && old_h == h) return;
    queue_layout(view);
    if (!s->autoresizes) return;
    ios_va subs = s->subviews;
    for (ios_va i = 0, n = subs ? ns_array_count(subs) : 0; i < n; i++) {
        ios_va sub = ns_array_at(subs, i);
        struct view_state *c = VS(sub);
        if (!c->mask) continue;
        double sx = c->x, sy = c->y, sw = c->w, sh = c->h;
        resize_axis(old_w, w, c->mask & 7, &sx, &sw);
        resize_axis(old_h, h, (c->mask >> 3) & 7, &sy, &sh);
        resize_frame(sub, sx, sy, sw, sh);
    }
}
static void view_setFrame(ios_reg *r)
{
    struct cgrect rc;
    rect_arg(r, &rc);
    resize_frame(r[0], rc.x, rc.y, rc.w, rc.h);
}
static void view_autoresizes(ios_reg *r) { r[0] = VS(r[0])->autoresizes; }
static void view_setAutoresizes(ios_reg *r) { VS(r[0])->autoresizes = (int8_t)r[2] != 0; }
static void view_autoresizingMask(ios_reg *r) { r[0] = VS(r[0])->mask; }
static void view_setAutoresizingMask(ios_reg *r) { VS(r[0])->mask = (uint32_t)r[2]; }
static void queue_tree(ios_va view);
static int attached_to_window(ios_va view);
static void view_detach(ios_va view)
{
    ios_va parent = VS(view)->superview;
    if (!parent) return;
    ios_va subs = VS(parent)->subviews;
    VS(view)->superview = 0;
    for (ios_va i = 0, count = ns_array_count(subs); i < count; i++) {
        if (ns_array_at(subs,i) == view) {
            ios_objc_send(subs,"removeObjectAtIndex:",i,0,0);
            queue_layout(parent);
            break;
        }
    }
}
static void view_addSubview(ios_reg *r)
{
    if (!r[2] || r[0] == r[2]) return;
    struct view_state *s = VS(r[0]);
    if (!s->subviews) s->subviews = ios_objc_retain(ns_array());
    ios_objc_retain(r[2]);
    view_detach(r[2]);
    ns_array_add(s->subviews, r[2]);
    ios_objc_release(NULL,r[2]);
    VS(r[2])->superview = r[0];
    if (attached_to_window(r[0])) {
        queue_layout(r[0]);
        queue_tree(r[2]);
    }
}
static void view_subviews(ios_reg *r)
{
    ios_va subs = VS(r[0])->subviews;
    r[0] = subs ? subs : ns_array();
}
static void view_superview(ios_reg *r) { r[0] = VS(r[0])->superview; }
static void view_removeFromSuperview(ios_reg *r) { view_detach(r[0]); }
/* Geometry is stored as bounds, position and anchorPoint in layer space. */
struct layer_state {
    double bx, by, w, h, px, py, ax, ay, scale;
    ios_va delegate, opaque, gravity, min_filter, mag_filter;
    ios_va redraw_bounds, needs_display, next_dirty, parent, children, contents;
    double drawable_w, drawable_h;                   /* CAMetalLayer */
    ios_va device, pixel_format, framebuffer_only, max_drawables;
};
#define LS(l) ((struct layer_state *)gp((l) + STATE_AT))

/* UIKit tells a view's layer the view's scale; a layer class of the app (MGLLayer) passes it on to its sublayers. */
static void layer_apply_scale(ios_va layer, double scale)
{
    LS(layer)->scale = scale;
    ios_va sel = ios_objc_sel("setContentsScale:"), imp = ios_objc_imp(layer, sel);
    if (imp && ios_guest64) ios_call_double(imp, layer, sel, scale);
}
static void view_layer(ios_reg *r)
{
    struct view_state *s = VS(r[0]);
    if (!s->layer) {
        ios_va cls = ios_objc_send(ios_objc_isa(r[0]), "layerClass", 0, 0, 0);
        ios_va layer = ios_objc_send(cls ? cls : ios_objc_class("CALayer"), "layer", 0, 0, 0);
        s->layer = ios_objc_retain(layer);
        ios_objc_send(layer, "setDelegate:", r[0], 0, 0);
        layer_apply_scale(layer, s->scale);
    }
    r[0] = s->layer;
}
/* The size in pixels of a CAMetalLayer's drawable: what the app set, else its bounds at the layer's scale. */
void ios_layer_drawable_size(ios_va layer, unsigned *w, unsigned *h)
{
    struct layer_state *s = LS(layer);
    *w = (unsigned)(s->drawable_w > 0 ? s->drawable_w : s->w * s->scale);
    *h = (unsigned)(s->drawable_h > 0 ? s->drawable_h : s->h * s->scale);
}
static void layer_init(ios_reg *r)
{
    struct layer_state *s = LS(r[0]);
    s->ax = s->ay = 0.5;
    s->scale = 1.0;
}
static ios_va dirty_layers;
static void layer_set_needs_display(ios_reg *r)
{
    struct layer_state *s = LS(r[0]);
    if (s->needs_display) return;
    s->needs_display = 1;
    s->next_dirty = dirty_layers;
    dirty_layers = ios_objc_retain(r[0]);
}
static void layer_needs_display(ios_reg *r) { r[0] = LS(r[0])->needs_display; }
static void layer_set_redraw_bounds(ios_reg *r) { LS(r[0])->redraw_bounds = (int8_t)r[2] != 0; }
static void layer_redraw_bounds(ios_reg *r) { r[0] = LS(r[0])->redraw_bounds; }
static void layers_flush_display(void)
{
    ios_va layer = dirty_layers;
    dirty_layers = 0;
    while (layer) {
        struct layer_state *s = LS(layer);
        ios_va next = s->next_dirty;
        s->next_dirty = s->needs_display = 0;
        ios_objc_send(layer, "display", 0, 0, 0);
        ios_objc_release(NULL, layer);
        layer = next;
    }
}
/* UIKit lays out a view when its backing layer's sublayer list changes. */
static void layout_backing_view(ios_va layer)
{
    ios_va view = LS(layer)->delegate;
    if (view && ios_objc_is_kind_of(view, "UIView") && VS(view)->layer == layer)
        queue_layout(view);
}
static void layer_detach(ios_va child)
{
    struct layer_state *s = LS(child);
    if (!s->parent) return;
    layout_backing_view(s->parent);
    ios_va list = LS(s->parent)->children;
    s->parent = 0;
    for (ios_va i = 0, n = ns_array_count(list); i < n; i++) {
        if (ns_array_at(list, i) == child) {
            ios_objc_send(list, "removeObjectAtIndex:", i, 0, 0);
            return;
        }
    }
}
static void layer_add(ios_reg *r)
{
    ios_va child = r[2];
    if (!child) return;
    struct layer_state *s = LS(r[0]);
    for (ios_va p = r[0]; p; p = LS(p)->parent)
        if (p == child) return;
    if (!s->children) s->children = ios_objc_retain(ns_array());
    ios_objc_retain(child);
    layer_detach(child);
    ns_array_add(s->children, child);
    LS(child)->parent = r[0];
    layout_backing_view(r[0]);
    ios_objc_release(NULL, child);
}
static void layer_remove(ios_reg *r) { layer_detach(r[0]); }
static void layer_parent(ios_reg *r) { r[0] = LS(r[0])->parent; }
static void layer_children(ios_reg *r)
{
    ios_va list = LS(r[0])->children;
    r[0] = ns_array_count(list) ? ios_objc_autorelease(ios_objc_send(list, "copy", 0, 0, 0)) : 0;
}
static void layer_set_contents(ios_reg *r)
{
    struct layer_state *s = LS(r[0]);
    ios_va old = s->contents;
    s->contents = ios_objc_retain(r[2]);
    ios_objc_release(NULL, old);
}
static void layer_contents(ios_reg *r) { r[0] = LS(r[0])->contents; }
static void layer_set_frame(ios_reg *r)
{
    struct layer_state *s = LS(r[0]);
    struct cgrect rc;
    rect_arg(r, &rc);
    if (rc.w != s->w || rc.h != s->h) {
        layout_backing_view(r[0]);
        if (s->redraw_bounds) layer_set_needs_display(r);
    }
    s->w = rc.w; s->h = rc.h;
    s->px = rc.x + s->ax * s->w;
    s->py = rc.y + s->ay * s->h;
}
/* The backing layer of a view has the view's geometry. */
static struct view_state *backing_view(ios_va layer)
{
    ios_va view = LS(layer)->delegate;
    return view && ios_objc_is_kind_of(view, "UIView") && VS(view)->layer == layer ? VS(view) : NULL;
}
static void layer_frame(ios_reg *r)
{
    struct view_state *v = backing_view(r[0]);
    struct layer_state *s = LS(r[0]);
    if (v) rect_ret(r, v->x, v->y, v->w, v->h);
    else rect_ret(r, s->px - s->ax * s->w, s->py - s->ay * s->h, s->w, s->h);
}
static void layer_bounds(ios_reg *r)
{
    struct view_state *v = backing_view(r[0]);
    struct layer_state *s = LS(r[0]);
    if (v) rect_ret(r, 0, 0, v->w, v->h);
    else rect_ret(r, s->bx, s->by, s->w, s->h);
}
static void layer_set_bounds(ios_reg *r)
{
    struct layer_state *s = LS(r[0]);
    struct cgrect rc;
    rect_arg(r, &rc);
    if (rc.x != s->bx || rc.y != s->by || rc.w != s->w || rc.h != s->h) {
        layout_backing_view(r[0]);
        if (s->redraw_bounds) layer_set_needs_display(r);
    }
    s->bx = rc.x; s->by = rc.y; s->w = rc.w; s->h = rc.h;
}
static void layer_set_position(ios_reg *r)
{
    struct layer_state *s = LS(r[0]);
    s->px = cg_arg(r, 0, 2); s->py = cg_arg(r, 1, 3);
}
static void layer_set_anchor(ios_reg *r)
{
    struct layer_state *s = LS(r[0]);
    s->ax = cg_arg(r, 0, 2); s->ay = cg_arg(r, 1, 3);
}
static void layer_set_scale(ios_reg *r) { LS(r[0])->scale = cg_arg(r, 0, 2); }
static void layer_scale(ios_reg *r) { cg_ret(r, LS(r[0])->scale); }
static void layer_copy_property_retained(ios_va *slot, ios_va value)
{
    ios_objc_retain(value);
    ios_objc_release(NULL, *slot);
    *slot = value;
}
/* CAMetalLayer: its properties are plain state that the Metal host reads back through the same selectors. */
static void metal_set_device(ios_reg *r) { layer_copy_property_retained(&LS(r[0])->device, r[2]); }
static void metal_device(ios_reg *r) { r[0] = LS(r[0])->device; }
static void metal_set_format(ios_reg *r) { LS(r[0])->pixel_format = r[2]; }
static void metal_format(ios_reg *r) { r[0] = LS(r[0])->pixel_format; }
static void metal_set_fb_only(ios_reg *r) { LS(r[0])->framebuffer_only = (int8_t)r[2] != 0; }
static void metal_fb_only(ios_reg *r) { r[0] = LS(r[0])->framebuffer_only; }
static void metal_set_max_drawables(ios_reg *r) { LS(r[0])->max_drawables = r[2]; }
static void metal_max_drawables(ios_reg *r) { r[0] = LS(r[0])->max_drawables ? LS(r[0])->max_drawables : 3; }
static void metal_set_drawable_size(ios_reg *r)
{
    LS(r[0])->drawable_w = cg_arg(r, 0, 2);
    LS(r[0])->drawable_h = cg_arg(r, 1, 3);
}
static void metal_drawable_size(ios_reg *r) { pair_ret(r, LS(r[0])->drawable_w, LS(r[0])->drawable_h); }
static void layer_set_opaque(ios_reg *r) { LS(r[0])->opaque = (int8_t)r[2] != 0; }
static void layer_opaque(ios_reg *r) { r[0] = LS(r[0])->opaque; }
static void layer_copy_property(ios_va *slot, ios_va value)
{
    if (*slot == value) return;
    ios_va old = *slot;
    *slot = ios_objc_send(value, "copy", 0, 0, 0);
    ios_objc_release(NULL, old);
}
static void layer_set_gravity(ios_reg *r) { layer_copy_property(&LS(r[0])->gravity, r[2]); }
static void layer_set_min_filter(ios_reg *r) { layer_copy_property(&LS(r[0])->min_filter, r[2]); }
static void layer_set_mag_filter(ios_reg *r) { layer_copy_property(&LS(r[0])->mag_filter, r[2]); }
static void layer_gravity(ios_reg *r) {
    ios_va value = LS(r[0])->gravity;
    r[0] = value ? value : ns_string("resize");
}
static void layer_min_filter(ios_reg *r) {
    ios_va value = LS(r[0])->min_filter;
    r[0] = value ? value : ns_string("linear");
}
static void layer_mag_filter(ios_reg *r) {
    ios_va value = LS(r[0])->mag_filter;
    r[0] = value ? value : ns_string("linear");
}
static void layer_new(ios_reg *r)
{
    ios_va obj = ios_objc_send(r[0], "alloc", 0, 0, 0);
    r[0] = ios_objc_autorelease(ios_objc_send(obj, "init", 0, 0, 0));
}
/* CALayer's delegate is non-owning. displayLayer: supplies backing contents. */
static void layer_set_delegate(ios_reg *r) { LS(r[0])->delegate = r[2]; }
static void layer_delegate(ios_reg *r) { r[0] = LS(r[0])->delegate; }
static void layer_display(ios_reg *r)
{
    ios_va delegate = LS(r[0])->delegate;
    ios_va sel = ios_objc_sel("displayLayer:");
    if (delegate && ios_objc_responds(ios_objc_isa(delegate), sel))
        ios_objc_send_sel(delegate, sel, r[0], 0);
}
static void view_layerClass(ios_reg *r) { r[0] = ios_objc_class("CALayer"); }
static void view_scale(ios_reg *r) { cg_ret(r, VS(r[0])->scale); }
static void view_setScale(ios_reg *r)
{
    struct view_state *s = VS(r[0]);
    s->scale = cg_arg(r, 0, 2);
    if (s->layer) layer_apply_scale(s->layer, s->scale);
}
static void view_flag(ios_reg *r, unsigned mask)
{
    struct view_state *s = VS(r[0]);
    s->flags = (int8_t)r[2] ? s->flags | mask : s->flags & ~mask;
}
static void view_interaction(ios_reg *r) { r[0] = !(VS(r[0])->flags & 4); }
static void view_setInteraction(ios_reg *r)
{
    struct view_state *s = VS(r[0]);
    s->flags = (int8_t)r[2] ? s->flags & ~4u : s->flags | 4u;
}
static void view_hidden(ios_reg *r) { r[0] = (VS(r[0])->flags & 2) != 0; }
static void view_setHidden(ios_reg *r) { view_flag(r, 2); }
static void view_clearsContext(ios_reg *r) { r[0] = VS(r[0])->flags & 1; }
static void view_setClearsContext(ios_reg *r) { view_flag(r, 1); }
static ios_va the_root;
static void window_makeKey(ios_reg *r);
static void layer_class_eagl(ios_reg *r) { r[0] = ios_objc_class("CAEAGLLayer"); }


/* ---- layout: a view added to a visible window is laid out before the next frame ------------------------------- */
static int attached_to_window(ios_va view)
{
    for (int depth = 0; view && depth < 64; depth++) {
        if (view == the_window) return 1;
        view = VS(view)->superview;
    }
    return 0;
}
static void queue_tree(ios_va view)
{
    queue_layout(view);
    ios_va subs = VS(view)->subviews;
    for (ios_va i = 0, n = subs ? ns_array_count(subs) : 0; i < n; i++) queue_tree(ns_array_at(subs, i));
}
static void run_layout(void)
{
    while (layout_tail) {
        struct view_state *tail = VS(layout_tail);
        ios_va view = tail->next_layout;
        struct view_state *s = VS(view);
        if (view == layout_tail) layout_tail = 0;
        else tail->next_layout = s->next_layout;
        s->next_layout = 0;  /* A callback may enqueue the same view again. */
        if (attached_to_window(view)) defer_send(view, "layoutSubviews", 0, 0);
        ios_objc_release(NULL, view);
    }
}
static void view_setNeedsLayout(ios_reg *r) { queue_layout(r[0]); }
static void view_layoutIfNeeded(ios_reg *r) { (void)r; run_layout(); }
static void vc_attach(ios_va vc)
{
    ios_va view = ios_objc_send(vc, "view", 0, 0, 0);
    if (!view && ios_objc_responds(ios_objc_isa(vc), ios_objc_sel("loadView"))) {
        ios_objc_send(vc, "loadView", 0, 0, 0);
        view = ios_objc_send(vc, "view", 0, 0, 0);
    }
    if (ios_objc_responds(ios_objc_isa(vc), ios_objc_sel("viewDidLoad"))) ios_objc_send(vc, "viewDidLoad", 0, 0, 0);
    if (!view) return;
    ios_reg args[4] = { the_window, 0, view };
    view_addSubview(args);
    struct view_state *s = VS(view);
    s->x = s->y = 0; s->w = SCREEN_W; s->h = SCREEN_H;
    queue_tree(view);
    if (ios_objc_responds(ios_objc_isa(vc), ios_objc_sel("viewWillAppear:"))) ios_objc_send(vc, "viewWillAppear:", 0, 0, 0);
    if (ios_objc_responds(ios_objc_isa(vc), ios_objc_sel("viewDidAppear:"))) ios_objc_send(vc, "viewDidAppear:", 0, 0, 0);
}
static void window_setRoot(ios_reg *r) { the_root = r[2]; if (the_window) vc_attach(r[2]); }
static void window_initWithScene(ios_reg *r)        /* -initWithWindowScene: a window the size of the screen */
{
    view_init(r);
}

static void window_makeKey(ios_reg *r)
{
    the_window = r[0];
    queue_tree(r[0]);
    if (the_root) vc_attach(the_root);
}

/* ---- UIViewController ---------------------------------------------------------------------- */

struct vc_state { ios_va view; };
#define VCS(v) ((struct vc_state *)gp((v) + STATE_AT))
static void vc_setView(ios_reg *r) { VCS(r[0])->view = r[2]; }
static void vc_view(ios_reg *r) { r[0] = VCS(r[0])->view; }

/* ---- UIColor ---------------------------------------------------------------------------------- */

static void color_any(ios_reg *r)
{
    static ios_va color, image;
    r[0] = ios_objc_is_kind_of(r[0], "UIImage") || r[0] == ios_objc_class("UIImage") ? singleton(&image, "UIImage") : singleton(&color, "UIColor");
}

/* ---- NSBundle ------------------------------------------------------------------------------------ */

static ios_va main_bundle_path(void)
{
    char path[1100];
    snprintf(path, sizeof path, "%s/Payload/%s", ios_host_bundle_virtual() ? "" : "", "");
    return 0;
}
static const char *bundle_app_name(void)
{
    static char name[256];
    if (!name[0]) {
        char host[2048], dir[2048];
        ios_host_path(ios_host_bundle_virtual(), dir, sizeof dir);
        snprintf(host, sizeof host, "%s", dir);
        snprintf(name, sizeof name, "Payload");
        /* the .app directory name is found by listing Payload/ once */
    }
    return name;
}
static char app_dir_name[256];
static plist_t bundle_manifest;
void ios_uikit_set_bundle(const char *name, plist_t manifest)
{
    snprintf(app_dir_name, sizeof app_dir_name, "%s", name);
    bundle_manifest = manifest;
    const char *orient = plist_get_string_ptr(plist_dict_get_item(manifest, "UIInterfaceOrientation"), NULL);
    if (!orient) {
        plist_t supported = plist_dict_get_item(manifest, "UISupportedInterfaceOrientations~iphone");
        if (!supported) supported = plist_dict_get_item(manifest, "UISupportedInterfaceOrientations");
        orient = plist_get_string_ptr(plist_array_get_item(supported, 0), NULL);
    }
    static const char *const names[] = { "Portrait", "PortraitUpsideDown", "LandscapeLeft", "LandscapeRight" };
    interface_orientation = 1;
    if (orient && !strncmp(orient, "UIInterfaceOrientation", 22))
        for (unsigned i = 0; i < 4; i++)
            if (!strcmp(orient + 22, names[i])) interface_orientation = i + 1;
    char rotation[8];
    snprintf(rotation, sizeof rotation, "%d", host_orientation());
    setenv("ANDROID_SCREEN_ORIENTATION", rotation, 1);
}

extern plist_t ns_property_list(ios_va);
extern ios_va ns_date(double);
static ios_va bundle_value(plist_t value)
{
    switch (plist_get_node_type(value)) {
    case PLIST_STRING: return ns_string(plist_get_string_ptr(value, NULL));
    case PLIST_BOOLEAN: {
        uint8_t b; plist_get_bool_val(value, &b);
        return ns_number_int(b);
    }
    case PLIST_UINT: {
        uint64_t n; plist_get_uint_val(value, &n);
        return ns_number_int(n);
    }
    case PLIST_DATE: {
#ifdef LUNARIA_LEGACY_PLIST_DATE
        int32_t sec, usec;
        plist_get_date_val(value,&sec,&usec);
        return ns_date((double)sec + 978307200.0 + usec / 1000000.0);
#else
        int64_t sec;
        plist_get_unix_date_val(value,&sec);
        return ns_date((double)sec);
#endif
    }
    case PLIST_REAL: {
        double number;
        plist_get_real_val(value, &number);
        return ns_number_double(number);
    }
    case PLIST_DATA: {
        uint64_t length;
        const char *p = plist_get_data_ptr(value, &length);
        return length <= UINT32_MAX ? ns_data(p, length) : 0;
    }
    case PLIST_ARRAY: {
        ios_va arr = ns_array();
        for (ios_va i = 0; i < plist_array_get_size(value); i++) {
            ios_va obj = bundle_value(plist_array_get_item(value, i));
            if (obj) ns_array_add(arr, obj);
        }
        return arr;
    }
    case PLIST_DICT: {
        ios_va dict = ns_dict();
        plist_dict_iter it = NULL;
        plist_dict_new_iter(value, &it);
        for (;;) {
            char *key = NULL; plist_t v = NULL;
            plist_dict_next_item(value, it, &key, &v);
            if (!v) break;
            ns_dict_set(dict, ns_string(key), bundle_value(v));
            free(key);
        }
        free(it);
        return dict;
    }
    default: return 0;
    }
}

static void bundle_main(ios_reg *r)
{
    static ios_va bundle;
    r[0] = singleton(&bundle, "NSBundle");
}
static void bundle_path(ios_reg *r)
{
    char path[1200];
    snprintf(path, sizeof path, "%s/%s", ios_host_bundle_virtual(), app_dir_name);
    r[0] = ns_string(path);
}
static void bundle_executable_path(ios_reg *r)
{
    const char *exe=plist_get_string_ptr(plist_dict_get_item(bundle_manifest,"CFBundleExecutable"),NULL);
    char path[2048];
    r[0]=exe && snprintf(path,sizeof path,"%s/%s/%s",ios_host_bundle_virtual(),app_dir_name,exe)<(int)sizeof path
         ? ns_string(path) : 0;
}
static void bundle_infoDictionary(ios_reg *r)
{
    static ios_va info;
    if (!info && bundle_manifest) info = ios_objc_retain(bundle_value(bundle_manifest));
    r[0] = info;
}
static void bundle_localizedString(ios_reg *r)         /* (key, value, table): fall back to value or key */
{
    r[0] = r[3] ? r[3] : r[2];
}

/* _NSGetExecutablePath(buf, uint32_t *size) */
static void dyld_executable_path(ios_reg *r)
{
    char path[2048];
    const char *exe = plist_get_string_ptr(plist_dict_get_item(bundle_manifest, "CFBundleExecutable"), NULL);
    int n = snprintf(path, sizeof path, "%s/%s/%s", ios_host_bundle_virtual(), app_dir_name, exe ? exe : "app");
    uint32_t room = ios_rd32(r[1]);
    ios_wr32(r[1], (uint32_t)n + 1);
    if ((uint32_t)n + 1 > room) { r[0] = (ios_reg)-1; return; }
    memcpy(gp(r[0]), path, (size_t)n + 1);
    r[0] = 0;
}

/* ---- NSProcessInfo ------------------------------------------------------------------------------------ */

#define W (ios_guest64 ? 8u : 4u)
#define W_ W
static void procinfo_shared(ios_reg *r)
{
    static ios_va info;
    r[0] = singleton(&info, "NSProcessInfo");
}
static void procinfo_name(ios_reg *r)
{
    const char *exe = plist_get_string_ptr(plist_dict_get_item(bundle_manifest, "CFBundleExecutable"), NULL);
    r[0] = ns_string(exe ? exe : "app");
}
static void procinfo_arguments(ios_reg *r)
{
    ios_va list = ns_array();
    ios_reg path[1];
    bundle_executable_path(path);
    if (path[0]) ns_array_add(list, path[0]);
    r[0] = list;
}
static void procinfo_environment(ios_reg *r) { r[0] = ns_dict(); }
static void procinfo_memory(ios_reg *r) { r[0] = (ios_reg)3 << 30; }
static void procinfo_cpus(ios_reg *r) { r[0] = 2; }
static void procinfo_uptime(ios_reg *r) { ios_ret_double(r, (double)clock() / CLOCKS_PER_SEC + 1000.0); }
static void procinfo_version_string(ios_reg *r) { r[0] = ns_string(ios_guest64 ? "Version 15.0 (Build 19A346)" : "Version 10.3.3 (Build 14G60)"); }
static void procinfo_hostname(ios_reg *r) { r[0] = ns_string("iPhone"); }
static void procinfo_version(ios_reg *r)           /* NSOperatingSystemVersion {major, minor, patch}, through x8 */
{
    ios_va out = ios_guest64 ? r[8] : r[12];
    ios_wrp(out, 15);
    ios_wrp(out + W, 0);
    ios_wrp(out + 2 * W, 0);
}
static void procinfo_at_least(ios_reg *r)          /* the version is passed by reference when it does not fit registers */
{
    ios_va v = ios_guest64 ? r[2] : r[2];
    r[0] = ios_guest64 ? (int64_t)ios_rdp(v) <= 15 : (int32_t)ios_rd32(v) <= 15;
}
static void procinfo_zero(ios_reg *r) { r[0] = 0; }
static void procinfo_unique(ios_reg *r) { r[0] = ns_string("00000000-0000-0000-0000-000000000000"); }

/* ---- NSUserDefaults ----------------------------------------------------------------------------------- */

static plist_t defaults;
static char defaults_file[2048];
static int defaults_dirty;
static int defaults_save(void);
static void defaults_at_exit(void) { defaults_save(); }
static void defaults_load(void)
{
    if (defaults) return;
    atexit(defaults_at_exit);
    const char *identifier=plist_get_string_ptr(plist_dict_get_item(bundle_manifest,"CFBundleIdentifier"),NULL);
    if (identifier && !strchr(identifier,'/')) {
        char path[1200], dir[2048];
        snprintf(path,sizeof path,"%s/Library/Preferences",ios_host_data_virtual());
        if (*ios_host_path(path,dir,sizeof dir) && !g_mkdir_with_parents(dir,0700) &&
            snprintf(defaults_file,sizeof defaults_file,"%s/%s.plist",dir,identifier)<(int)sizeof defaults_file)
            plist_read_from_file(defaults_file,&defaults,NULL);
    }
    if (!defaults || plist_get_node_type(defaults)!=PLIST_DICT) {
        plist_free(defaults); defaults=plist_new_dict();
    }
}
static int defaults_save(void)
{
    if (!defaults_dirty) return 1;
    char *bytes=NULL; uint32_t n=0;
    int ok=defaults_file[0] && plist_to_bin(defaults,&bytes,&n)==PLIST_ERR_SUCCESS &&
           g_file_set_contents(defaults_file,bytes,n,NULL);
    plist_mem_free(bytes);
    if (ok) defaults_dirty=0;
    return ok;
}
static void defaults_standard(ios_reg *r)
{
    static ios_va d;
    defaults_load();
    r[0]=singleton(&d,"NSUserDefaults");
}
static void defaults_objectForKey(ios_reg *r)
{
    char *key=ns_utf8(r[2]);
    r[0]=bundle_value(plist_dict_get_item(defaults,key));

    free(key);
}
static void defaults_remove(ios_reg *r)
{
    char *key=ns_utf8(r[2]);
    if (plist_dict_get_item(defaults,key)) {
        plist_dict_remove_item(defaults,key);
        defaults_dirty=1;
    }
    free(key);
}
static void defaults_setObject(ios_reg *r)
{
    if (!r[2]) { r[2]=r[3]; defaults_remove(r); return; }
    plist_t value=ns_property_list(r[2]);
    if (!value) return;
    char *key=ns_utf8(r[3]);
    plist_dict_set_item(defaults,key,value);
    defaults_dirty=1;
    free(key);
}
static void defaults_sync(ios_reg *r) { r[0]=defaults_save(); }
static void defaults_integerForKey(ios_reg *r)
{
    defaults_objectForKey(r);
    r[0]=ios_objc_send(r[0],"intValue",0,0,0);
}

/* +dictionaryWithContentsOfFile: / +arrayWithContentsOfFile: read a property list (XML or binary). */
static void plist_file_object(ios_reg *r, plist_type want)
{
    char *path = ns_utf8(r[2]), host[2048];
    plist_t node = NULL;
    plist_read_from_file(ios_host_path(path, host, sizeof host), &node, NULL);
    r[0] = node && plist_get_node_type(node) == want ? bundle_value(node) : 0;
    plist_free(node);
    free(path);
}
static void d_withContentsOfFile(ios_reg *r) { plist_file_object(r, PLIST_DICT); }
static void a_withContentsOfFile(ios_reg *r) { plist_file_object(r, PLIST_ARRAY); }

static void defaults_boolForKey(ios_reg *r)
{
    defaults_objectForKey(r);
    r[0] = r[0] ? (ios_objc_send(r[0], "boolValue", 0, 0, 0) & 0xff) != 0 : 0;
}
/* setBool:forKey: / setInteger:forKey: store an NSNumber under the key in r[3]. */
static void defaults_set_number(ios_reg *r, int64_t value)
{
    ios_va number = ns_number_int(value);
    r[2] = number;
    defaults_setObject(r);
}
static void defaults_setBool(ios_reg *r) { defaults_set_number(r, (r[2] & 0xff) != 0); }
static void defaults_setInteger(ios_reg *r) { defaults_set_number(r, (int64_t)(ios_guest64 ? r[2] : (int32_t)r[2])); }
static void defaults_register(ios_reg *r) { (void)r; }

static void tz_local(ios_reg *r) { static ios_va z; r[0] = singleton(&z, "NSTimeZone"); }
static void tz_seconds(ios_reg *r)
{
    time_t t = time(NULL);
    struct tm tm;
    localtime_r(&t, &tm);
    r[0] = (ios_va)tm.tm_gmtoff;
}
static void tz_name(ios_reg *r) { r[0] = ns_string("UTC"); }

/* ---- NSNotificationCenter, NSLocale, NSFileManager, NSThread ---------------------------------------------- */

static void center_default(ios_reg *r)
{
    static ios_va c;
    r[0] = singleton(&c, "NSNotificationCenter");
}
struct observer {
    ios_va center, receiver, selector, sender, block;   /* a block observer's receiver is the token handed back */
    char *name;
};
static struct observer *observers;
static size_t observer_count, observer_capacity;
static struct observer *observer_new(void)
{
    if (observer_count == observer_capacity) {
        size_t capacity = observer_capacity ? 2*observer_capacity : 16;
        void *next = realloc(observers,capacity*sizeof *observers);
        if (!next) return NULL;
        observers = next; observer_capacity = capacity;
    }
    return observers + observer_count++;
}
static void center_add(ios_reg *r)
{
    if (!r[2] || !r[3]) return;
    struct observer *o = observer_new();
    if (!o) return;
    ios_va name = ios_guest64 ? r[4] : ios_rd32(r[13]);
    *o = (struct observer){r[0],r[2],r[3],ios_guest64 ? r[5] : ios_rd32(r[13]+4),0,name ? ns_utf8(name) : NULL};
}
/* -addObserverForName:object:queue:usingBlock: (name, sender, queue, block); the result is the observer's token. */
static void center_add_block(ios_reg *r)
{
    ios_va name = r[2], sender = r[3], block = ios_guest64 ? r[5] : ios_rd32(r[13]);
    struct observer *o = block ? observer_new() : NULL;
    if (!o) { r[0] = 0; return; }
    ios_va token = ios_objc_new_object(ios_objc_class("NSObject"), 0);
    *o = (struct observer){r[0],token,0,sender,ios_objc_send(block,"copy",0,0,0),name ? ns_utf8(name) : NULL};
    r[0] = ios_objc_autorelease(token);
    ios_objc_retain(token);
}
static void center_remove(ios_reg *r)
{
    int filtered = r[1] == ios_objc_sel("removeObserver:name:object:");
    char *name = filtered && r[3] ? ns_utf8(r[3]) : NULL;
    ios_va sender = filtered ? (ios_guest64 ? r[4] : ios_rd32(r[13])) : 0;
    for (size_t i=observer_count; i--;) {
        struct observer *o = observers+i;
        if (o->center != r[0] || o->receiver != r[2] || (sender && sender != o->sender) ||
            (name && (!o->name || strcmp(name,o->name)))) continue;
        free(o->name);
        observers[i] = observers[--observer_count];
    }
    free(name);
}
static void center_deliver(ios_va center, ios_va name, ios_va sender, ios_va info)
{
    /* Snapshot matches before callbacks can change the observer table. */
    struct recipient { ios_va obj, sel, block; } local[8], *list = local;
    size_t count = 0, capacity = sizeof local / sizeof *local;
    char *str = NULL;
    for (size_t i=0; i<observer_count; i++) {
        const struct observer *o = observers+i;
        if (o->center != center || (o->sender && o->sender != sender)) continue;
        if (o->name) {
            if (!str) str = ns_utf8(name);
            if (!str || strcmp(o->name,str)) continue;
        }
        if (count == capacity) {
            capacity *= 2;
            void *next = realloc(list == local ? NULL : list,capacity*sizeof *list);
            if (!next) {
                while (count) ios_objc_release(NULL,list[--count].obj);
                break;
            }
            if (list == local) memcpy(next,local,sizeof local);
            list = next;
        }
        list[count++] = (struct recipient){ios_objc_retain(o->receiver),o->selector,o->block};
    }
    free(str);
    if (count) {
        ios_va note = ios_objc_new_object(ios_objc_class("NSNotification"),0);
        ios_wrp(note+W_,ios_objc_retain(name));
        ios_wrp(note+2*W_,ios_objc_retain(sender));
        ios_wrp(note+3*W_,ios_objc_retain(info));
        for (size_t i=0; i<count; i++) {
            if (list[i].block) ios_call(ios_rdp(list[i].block+(ios_guest64 ? 16 : 12)),list[i].block,note,0,0,NULL,0);
            else ios_objc_send_sel(list[i].obj,list[i].sel,note,0);
            ios_objc_release(NULL,list[i].obj);
        }
        ios_objc_release(NULL,note);
    }
    if (list != local) free(list);
}
static void center_post(ios_reg *r)
{
    ios_va info = r[1] == ios_objc_sel("postNotificationName:object:userInfo:") ? (ios_guest64 ? r[4] : ios_rd32(r[13])) : 0;
    center_deliver(r[0],r[2],r[3],info);
}
static void note_dealloc(ios_reg *r)
{
    for (unsigned i=1; i<=3; i++) ios_objc_release(NULL,ios_rdp(r[0]+i*W_));
    ios_free(r[0]-(ios_guest64 ? 16 : 8));
}
static void note_name(ios_reg *r) { r[0]=ios_rdp(r[0]+W_); }
static void note_sender(ios_reg *r) { r[0]=ios_rdp(r[0]+2*W_); }
static void note_info(ios_reg *r) { r[0]=ios_rdp(r[0]+3*W_); }
static unsigned orientation_clients;
static ios_va orientation_device, physical_orientation;
static void device_begin_orientation(ios_reg *r)
{
    if (!orientation_clients++) orientation_device = r[0];
}
static void device_end_orientation(ios_reg *r)
{
    if (orientation_clients && !--orientation_clients) physical_orientation = 0;
}
static void device_orientation(ios_reg *r) { r[0] = physical_orientation; }
static void device_orientation_pump(void)
{
    if (!orientation_clients || physical_orientation) return;
    physical_orientation = interface_orientation < 3 ? interface_orientation : 7-interface_orientation;
    ios_reg center[4]={0};
    center_default(center);
    center_deliver(center[0],ns_string("UIDeviceOrientationDidChangeNotification"),orientation_device,0);
}
static void locale_preferredLanguages_empty(ios_reg *r) { r[0] = ns_array(); }
static void locale_preferredLanguages(ios_reg *r)
{
    ios_va a = ns_array();
    ns_array_add(a, ns_string("en"));
    r[0] = a;
}
static void locale_current(ios_reg *r)
{
    static ios_va l;
    r[0] = singleton(&l, "NSLocale");
}
static void fm_default(ios_reg *r)
{
    static ios_va f;
    r[0] = singleton(&f, "NSFileManager");
}
static void fm_fileExists(ios_reg *r)
{
    char *p = ns_utf8(r[2]), host[2048];
    struct stat st;
    r[0] = !stat(ios_host_path(p, host, sizeof host), &st);
    free(p);
}


/* ---- NSFileHandle, NSFileManager, path helpers, NSBundle resources ------------------------------------------ */

#include <errno.h>
#define MAX_HANDLES 128
static FILE *handles[MAX_HANDLES];

static ios_va handle_open(ios_va cls, ios_va path, const char *mode)
{
    char *p = ns_utf8(path), host[2048];
    FILE *f = fopen(ios_host_path(p, host, sizeof host), mode);
    if (!f) fprintf(stderr, "[ios] open failed: %s (%s)\n", p, host);
    free(p);
    if (!f) return 0;
    for (ios_va i = 1; i < MAX_HANDLES; i++)
        if (!handles[i]) {
            handles[i] = f;
            ios_va obj = ios_objc_new_object(cls, 0);
            ios_wr32(obj + 4, i);
            return ios_objc_autorelease(obj);
        }
    fclose(f);
    return 0;
}
static FILE *handle_of(ios_va obj)
{
    ios_va i = obj ? ios_rd32(obj + 4) : 0;
    return i < MAX_HANDLES ? handles[i] : NULL;
}
static void fh_reading(ios_reg *r) { r[0] = handle_open(r[0], r[2], "rb"); }
static void fh_updating(ios_reg *r) { r[0] = handle_open(r[0], r[2], "r+b"); }
static void fh_writing(ios_reg *r) { r[0] = handle_open(r[0], r[2], "r+b"); }
static void fh_close(ios_reg *r)
{
    ios_va i = ios_rd32(r[0] + 4);
    if (i < MAX_HANDLES && handles[i]) { fclose(handles[i]); handles[i] = NULL; }
}
static void fh_read(ios_reg *r)                 /* readDataOfLength: */
{
    FILE *f = handle_of(r[0]);
    uint8_t *buf = malloc(r[2] ? r[2] : 1);
    size_t n = f ? fread(buf, 1, r[2], f) : 0;
    r[0] = ns_data(buf, (ios_va)n);
    free(buf);
}
static void fh_readToEnd(ios_reg *r)
{
    FILE *f = handle_of(r[0]);
    long here = f ? ftell(f) : 0, end = 0;
    if (f) { fseek(f, 0, SEEK_END); end = ftell(f); fseek(f, here, SEEK_SET); }
    ios_reg a[3] = { r[0], 0, (ios_va)(end - here) };
    fh_read(a);
    r[0] = a[0];
}
static void fh_seek(ios_reg *r)                 /* seekToFileOffset: (unsigned long long in r2:r3) */
{
    FILE *f = handle_of(r[0]);
    if (f) fseek(f, (long)r[2], SEEK_SET);
}
static void fh_offset(ios_reg *r)
{
    FILE *f = handle_of(r[0]);
    long v = f ? ftell(f) : 0;
    r[0] = (ios_va)v;
    r[1] = 0;
}
static void fh_seekEnd(ios_reg *r)
{
    FILE *f = handle_of(r[0]);
    long v = 0;
    if (f) { fseek(f, 0, SEEK_END); v = ftell(f); }
    r[0] = (ios_va)v;
    r[1] = 0;
}
static void fh_write(ios_reg *r)
{
    FILE *f = handle_of(r[0]);
    uint32_t n;
    const uint8_t *p = ns_data_bytes(r[2], &n);
    if (f && p) fwrite(p, 1, n, f);
}
static void fm_createFile(ios_reg *r)           /* createFileAtPath:contents:attributes: */
{
    char *p = ns_utf8(r[2]), host[2048];
    FILE *f = fopen(ios_host_path(p, host, sizeof host), "wb");
    free(p);
    if (f) {
        uint32_t n;
        const uint8_t *d = ns_data_bytes(r[3], &n);
        if (d) fwrite(d, 1, n, f);
        fclose(f);
    }
    r[0] = f != NULL;
}
static void fm_createDirectory(ios_reg *r)      /* createDirectoryAtPath:withIntermediateDirectories:attributes:error: */
{
    char *p = ns_utf8(r[2]), host[2048];
    ios_host_path(p, host, sizeof host);
    free(p);
    for (char *q = host + 1; ; q++) {
        if (*q == '/' || !*q) {
            char c = *q;
            *q = 0;
            mkdir(host, 0755);
            *q = c;
            if (!c) break;
        }
    }
    r[0] = 1;
}
static void s_lastPathComponent(ios_reg *r)
{
    char *a = ns_utf8(r[0]);
    const char *s = strrchr(a, '/');
    r[0] = ns_string(s ? s + 1 : a);
    free(a);
}
static void s_deleteLastPathComponent(ios_reg *r)
{
    char *a = ns_utf8(r[0]);
    char *s = strrchr(a, '/');
    if (s) *(s == a ? s + 1 : s) = 0;
    r[0] = ns_string(a);
    free(a);
}
static void s_pathExtension(ios_reg *r)
{
    char *a = ns_utf8(r[0]);
    const char *s = strrchr(a, '.'), *slash = strrchr(a, '/');
    r[0] = ns_string(s && (!slash || s > slash) ? s + 1 : "");
    free(a);
}
static void bundle_pathForResource(ios_reg *r)  /* pathForResource:ofType: */
{
    char *name = ns_utf8(r[2]), *type = r[3] ? ns_utf8(r[3]) : strdup(""), path[2048], host[2048];
    snprintf(path, sizeof path, "%s/%s/%s%s%s", ios_host_bundle_virtual(), app_dir_name, name, *type ? "." : "", type);
    struct stat st;
    r[0] = !stat(ios_host_path(path, host, sizeof host), &st) ? ns_string(path) : 0;
    free(name); free(type);
}
static void bundle_resourcePath(ios_reg *r) { bundle_path(r); }
static void bundle_url_of(ios_reg *r, const char *sub)
{
    char path[1300];
    snprintf(path, sizeof path, "%s/%s%s%s", ios_host_bundle_virtual(), app_dir_name, *sub ? "/" : "", sub);
    r[0] = ns_file_url(path, 1);
}
static void bundle_bundleURL(ios_reg *r) { bundle_url_of(r, ""); }
static void bundle_receiptURL(ios_reg *r) { bundle_url_of(r, "StoreKit/receipt"); }   /* absent: a sideloaded app has none */
static void bundle_privateFrameworksURL(ios_reg *r) { bundle_url_of(r, "Frameworks"); }
static void bundle_sharedFrameworksURL(ios_reg *r) { bundle_url_of(r, "SharedFrameworks"); }
static void bundle_plugInsURL(ios_reg *r) { bundle_url_of(r, "PlugIns"); }
static void bundle_executableURL(ios_reg *r)
{
    const char *exe = plist_get_string_ptr(plist_dict_get_item(bundle_manifest, "CFBundleExecutable"), NULL);
    char path[1300];
    snprintf(path, sizeof path, "%s/%s/%s", ios_host_bundle_virtual(), app_dir_name, exe ? exe : "app");
    r[0] = ns_file_url(path, 0);
}
static void bundle_urlForResource(ios_reg *r)       /* URLForResource:withExtension: */
{
    ios_reg a[4] = { r[0], 0, r[2], r[3] };
    bundle_pathForResource(a);
    if (!a[0]) { r[0] = 0; return; }
    char *path = ns_utf8(a[0]);
    r[0] = ns_file_url(path, 0);
    free(path);
}
static void bundle_subpath(ios_reg *r, const char *sub)
{
    char path[1300];
    snprintf(path, sizeof path, "%s/%s/%s", ios_host_bundle_virtual(), app_dir_name, sub);
    r[0] = ns_string(path);
}
static void bundle_privateFrameworksPath(ios_reg *r) { bundle_subpath(r, "Frameworks"); }
static void bundle_sharedFrameworksPath(ios_reg *r) { bundle_subpath(r, "SharedFrameworks"); }
static void bundle_builtInPlugInsPath(ios_reg *r) { bundle_subpath(r, "PlugIns"); }
static void bundle_identifier(ios_reg *r)
{
    const char *id = plist_get_string_ptr(plist_dict_get_item(bundle_manifest, "CFBundleIdentifier"), NULL);
    r[0] = id ? ns_string(id) : 0;
}
static void bundle_infoValue(ios_reg *r)               /* objectForInfoDictionaryKey: */
{
    char *key = ns_utf8(r[2]);
    plist_t value = bundle_manifest ? plist_dict_get_item(bundle_manifest, key) : NULL;

    free(key);
    r[0] = value ? bundle_value(value) : 0;
}
static void bundle_forClass(ios_reg *r) { bundle_main(r); }

/* ---- timers, display links, delayed performs: the run loop -------------------------------------------------- */

struct timer {
    ios_va object, target, sel, info, arg;
    double next, interval;
    int kind, repeats, active, frames;
};
enum { T_TIMER, T_LINK, T_PERFORM };
static struct timer *timers;
static ios_va timer_count, timer_cap;

static double now(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (double)t.tv_sec + t.tv_nsec / 1e9;
}

static ios_va timer_add(const struct timer *t, const char *cls)
{
    if (timer_count == timer_cap) {
        timer_cap = timer_cap ? timer_cap * 2 : 64;
        timers = realloc(timers, timer_cap * sizeof *timers);
    }
    ios_va id = timer_count++;
    timers[id] = *t;
    timers[id].active = 1;
    ios_va obj = cls ? ios_objc_new_object(ios_objc_class(cls), 0) : 0;
    if (obj) ios_wr32(obj + W_, id + 1);
    timers[id].object = obj;
    return obj;
}
static double dbl_arg(const ios_reg *r, int i)
{
    uint64_t bits = (uint64_t)r[i + 1] << 32 | r[i];
    double d;
    memcpy(&d, &bits, 8);
    return d;
}
/* +scheduledTimerWithTimeInterval:target:selector:userInfo:repeats: (double in r2:r3) */
static void timer_scheduled(ios_reg *r)
{
    struct timer t;
    if (ios_guest64) {
        double interval = ios_arg_double(r, 0, 2);
        t = (struct timer){ .target = r[2], .sel = r[3], .info = r[4], .repeats = (r[5] & 0xff) != 0,
                            .interval = interval, .next = now() + interval, .kind = T_TIMER };
    } else {
        double interval = dbl_arg(r, 2);
        t = (struct timer){ .target = r[13] ? ios_rd32(r[13]) : 0, .sel = ios_rd32(r[13] + 4),
                            .info = ios_rd32(r[13] + 8), .repeats = (int)ios_rd32(r[13] + 12),
                            .interval = interval, .next = now() + interval, .kind = T_TIMER };
    }
    r[0] = ios_objc_autorelease(timer_add(&t, "NSTimer"));
}
static void timer_is_valid(ios_reg *r)
{
    ios_va id = ios_rd32(r[0] + W_);
    r[0] = id && id <= timer_count && timers[id - 1].active;
}
static void timer_invalidate(ios_reg *r)
{
    ios_va id = ios_rd32(r[0] + W_);
    if (id && id <= timer_count) timers[id - 1].active = 0;
}
static void link_create(ios_reg *r)                  /* +displayLinkWithTarget:selector: */
{
    struct timer t = { .target = r[2], .sel = r[3], .interval = 1.0 / 60, .frames = 1, .kind = T_LINK, .repeats = 1 };
    t.next = now() + t.interval;
    r[0] = ios_objc_autorelease(timer_add(&t, "CADisplayLink"));
}
static void link_setFrameInterval(ios_reg *r)
{
    ios_va id = ios_rd32(r[0] + W_);
    if (id && id <= timer_count) {
        timers[id - 1].frames = r[2] ? (int)r[2] : 1;
        timers[id - 1].interval = timers[id - 1].frames / 60.0;
    }
}
static void link_setPreferred(ios_reg *r)
{
    ios_va id = ios_rd32(r[0] + W_);
    if (!id || id > timer_count) return;
    int fps = (int)r[2];
    timers[id - 1].frames = fps > 0 && fps < 60 ? 60 / fps : 1;
    timers[id - 1].interval = timers[id - 1].frames / 60.0;
}
static void link_setPaused(ios_reg *r)
{
    ios_va id = ios_rd32(r[0] + W_);
    if (id && id <= timer_count) timers[id - 1].active = !(r[2] & 0xff);
}
static void link_paused(ios_reg *r)
{
    ios_va id = ios_rd32(r[0] + W_);
    r[0] = id && id <= timer_count && !timers[id - 1].active;
}
static void link_timestamp(ios_reg *r) { cg_ret(r, now()); }
static void link_duration(ios_reg *r) { cg_ret(r, 1.0 / 60); }
/* -performSelector:withObject:afterDelay: (double in r4:r5 after the three words) */
static void perform_afterDelay(ios_reg *r)
{
    double d;
    if (ios_guest64) d = ios_arg_double(r, 0, 4);
    else {
        uint64_t bits = (uint64_t)ios_rd32(r[13] + 4) << 32 | ios_rd32(r[13]);
        memcpy(&d, &bits, 8);
    }
    struct timer t = { .target = r[0], .sel = r[2], .arg = r[3], .next = now() + d, .kind = T_PERFORM };
    timer_add(&t, NULL);
}
static ios_va *runloops;
static size_t runloop_count;
static ios_va runloop_for_thread(ios_va tid)
{
    if (tid >= runloop_count) {
        size_t n = (size_t)tid + 1;
        ios_va *slots = realloc(runloops, n * sizeof *slots);
        if (!slots) return 0;
        memset(slots + runloop_count, 0, (n-runloop_count)*sizeof *slots);
        runloops = slots;
        runloop_count = n;
    }
    return singleton(&runloops[tid], "NSRunLoop");
}
static void runloop_current(ios_reg *r) { r[0] = runloop_for_thread(current_tid()); }
static void runloop_main(ios_reg *r) { r[0] = runloop_for_thread(0); }
static void connection_pump(ios_va loop, const char *mode);

/* Run due timers; returns the time until the next one. */
static double fire_due(void)
{
    double t = now(), wait = 0.016;
    for (ios_va i = 0; i < timer_count; i++) {
        struct timer *k = &timers[i];
        if (!k->active) continue;
        if (k->next <= t) {
            if (k->kind == T_PERFORM || !k->repeats) k->active = 0;
            else k->next += k->interval > 0 ? k->interval : 0.016;
            if (k->next < t && k->active) k->next = t + k->interval;
            defer_send_sel(k->target, k->sel, k->kind == T_PERFORM ? k->arg : k->object, 0);
            k = &timers[i];
        }
        if (k->active && k->next - t < wait) wait = k->next - t;
    }
    return wait > 0 ? wait : 0;
}


/* EAGL allocates storage for the currently bound renderbuffer. Guest framebuffer
 * attachments and offscreen rendering use the common GL service directly. */
extern int arm_exec_host_egl_init(void);
extern void arm_exec_host_fb_size(int *w, int *h);
extern ios_va ios_gles1_drawable_storage(ios_va target, int width, int height);
extern void ios_gles1_present_blit(ios_va host_fbo, int w, int h);
static ios_va win_host_fbo;
static int egl_ready;
extern uintptr_t ios_gles1_create_context(void);
extern int ios_gles1_select_context(uintptr_t);

static void eagl_alloc(ios_reg *r) { r[0] = ios_objc_new_object(r[0], 0); }
static void eagl_initWithAPI(ios_reg *r)
{
    if (!egl_ready) egl_ready = arm_exec_host_egl_init();
    if (!egl_ready) fprintf(stderr, "[ios] no host GL context\n");
    if (!egl_ready) { r[0] = 0; return; }
    uintptr_t context = r[2] == 1 ? ios_gles1_create_context() : 0;
    memcpy(gp(r[0] + 8), &context, sizeof context);
    ios_wr32(r[0] + 4, r[2]);
}
static ios_va current_context;
static void eagl_setCurrent(ios_reg *r)
{
    uintptr_t context = 0;
    if (r[2]) memcpy(&context, gp(r[2] + 8), sizeof context);
    if (!ios_gles1_select_context(context)) { r[0] = 0; return; }
    current_context = r[2];
    r[0] = 1;
}
static void eagl_current(ios_reg *r) { r[0] = current_context; }
static void eagl_renderbufferStorage(ios_reg *r)
{
    int w, h;
    arm_exec_host_fb_size(&w, &h);
    win_host_fbo = ios_gles1_drawable_storage(r[2], w, h);
    r[0] = win_host_fbo != 0;
}
extern int ios_gles1_snapshot(const char *path, int w, int h, ios_va host_fbo);
/* LUNARIA_IOS_SHOTS="seconds,seconds,...": write the presented frame to LUNARIA_DUMP_DIR/ios_<n>.ppm */
static void maybe_snapshot(void)
{
    static int parsed, count, next;
    static double at[16], start;
    if (!parsed) {
        parsed = 1;
        const char *e = getenv("LUNARIA_IOS_SHOTS");
        while (e && *e && count < 16) { at[count++] = atof(e); e = strchr(e, ','); if (e) e++; }
        start = now();
    }
    if (next < count && now() - start >= at[next]) {
        char path[256];
        int w, h;
        arm_exec_host_fb_size(&w, &h);
        const char *dir = getenv("LUNARIA_DUMP_DIR");
        snprintf(path, sizeof path, "%s/ios_%d.ppm", dir ? dir : "/tmp", next);
        ios_gles1_snapshot(path, w, h, win_host_fbo);
        next++;
    }
}
static void eagl_present(ios_reg *r)
{
    maybe_snapshot();
    if (win_host_fbo) {
        int w = 0, h = 0;
        arm_exec_host_fb_size(&w, &h);
        ios_gles1_present_blit(win_host_fbo, w, h);
    }
    ios_host_jump(ios_host_native_stub("eglSwapBuffers"));
    r[0] = 1;
}


/* CF-style references share the Objective-C retain count. The provider's
 * release callback owns the bytes until the final image reference is gone. */
struct cg_provider { ios_va isa, info, data, size, release; };
struct cg_image {
    ios_va isa, w, h, component_bits, pixel_bits, stride, colorspace, bitmap, provider, decoded, interpolate, intent;
};
static void cg_provider_create(ios_reg *r)
{
    ios_va obj = ios_objc_new_object(ios_objc_class("CGDataProvider"), 0);
    if (obj) {
        struct cg_provider *p = gp(obj);
        p->info = r[0]; p->data = r[1]; p->size = r[2]; p->release = r[3];
    }
    r[0] = obj;
}
static void cg_provider_dealloc(ios_reg *r)
{
    struct cg_provider *p = gp(r[0]);
    if (p->release) ios_call(p->release, p->info, p->data, p->size, 0, NULL, 0);
    ios_free(r[0] - (ios_guest64 ? 16u : 8u));
}
static void cg_device_rgb(ios_reg *r) { r[0] = ios_objc_new_object(ios_objc_class("CGColorSpace"), 0); }
static void cg_image_create(ios_reg *r)
{
    ios_va stride = ios_arg(r, 4), space = ios_arg(r, 5), bitmap = ios_arg(r, 6), provider = ios_arg(r, 7);
    if (!provider || !r[0] || !r[1] || !r[2] || !r[3] ||
        (uint64_t)r[0] * r[3] > (uint64_t)stride * 8 ||
        (uint64_t)r[1] * stride > ((struct cg_provider *)gp(provider))->size) {
        r[0] = 0; return;
    }
    if (getenv("LUNARIA_TRACE_IOS_DRAW"))
        fprintf(stderr, "[cg] image %" PRIu64 "x%" PRIu64 ", component %" PRIu64 " pixel %" PRIu64
                        " stride %" PRIu64 " bitmap %#" PRIx64 "\n",
                r[0], r[1], r[2], r[3], stride, bitmap);
    ios_va obj = ios_objc_new_object(ios_objc_class("CGImage"), 0);
    if (obj) {
        struct cg_image *img = gp(obj);
        img->w = r[0]; img->h = r[1]; img->component_bits = r[2]; img->pixel_bits = r[3];
        img->stride = stride; img->bitmap = bitmap;
        img->colorspace = ios_objc_retain(space); img->provider = ios_objc_retain(provider);
    }
    r[0] = obj;
}
extern unsigned char *luna_overlay_image_decode(const void *, size_t, int *, int *);
extern void luna_overlay_image_free(unsigned char *);
static void cg_image_from_jpeg(ios_reg *r)
{
    struct cg_provider *p = r[0] ? gp(r[0]) : NULL;
    const unsigned char *src = p && p->data ? gp(p->data) : NULL;
    ios_va provider = r[0];
    r[0] = 0;
    if (!src || p->size < 2 || src[0] != 0xff || src[1] != 0xd8) return;
    int w, h;
    unsigned char *rgba = luna_overlay_image_decode(src, p->size, &w, &h);
    if (!rgba) return;
    uint64_t size = (uint64_t)w * h * 4;
    ios_va data = size <= UINT32_MAX ? ios_malloc((ios_va)size) : 0;
    if (data) {
        if (r[1]) {
            const float *range = gp(r[1]);
            for (size_t i = 0; i < size; i += 4)
                for (unsigned c = 0; c < 3; ++c) {
                    float lo = range[2*c], hi = range[2*c+1];
                    rgba[i+c] = (unsigned char)lrintf(fmaxf(0, fminf(255, 255*lo + rgba[i+c]*(hi-lo))));
                }
        }
        memcpy(gp(data), rgba, size);
        r[0] = ios_objc_new_object(ios_objc_class("CGImage"), 0);
        if (r[0]) {
            struct cg_image *img = gp(r[0]);
            img->decoded = data;
            img->w = w; img->h = h; img->stride = w * 4;
            img->pixel_bits = 32; img->component_bits = 8; img->bitmap = 5;
            img->provider = ios_objc_retain(provider);
            img->colorspace = ios_objc_new_object(ios_objc_class("CGColorSpace"), 0);
            img->interpolate = r[2]; img->intent = r[3];
        } else ios_free(data);
    }
    luna_overlay_image_free(rgba);
}
struct cg_bitmap { ios_va isa, data, w, h, stride, format, space, owned; };
static void cg_bitmap_create(ios_reg *r)
{
    ios_va data = r[0], w = r[1], h = r[2], stride = ios_arg(r, 4), format = ios_arg(r, 6);
    r[0] = 0;
    unsigned alpha = format & 31;
    if (!w || !h || r[3] != 8 || !ios_arg(r, 5) || w > UINT32_MAX/4 ||
        !(alpha == 1 || alpha == 2 || alpha == 5 || alpha == 6)) return;
    if (!stride && !data) stride = 4*w;
    if (stride < 4*w || h > UINT32_MAX/stride) return;
    ios_va obj = ios_objc_new_object(ios_objc_class("CGContext"), 0);
    if (!obj) return;
    struct cg_bitmap *ctx = gp(obj);
    if (!data) {
        data = ios_malloc(h*stride);
        if (!data) { ios_objc_release(NULL, obj); return; }
        memset(gp(data), 0, h*stride);
        ctx->owned = 1;
    }
    ctx->data = data; ctx->w = w; ctx->h = h; ctx->stride = stride;
    ctx->format = format; ctx->space = ios_objc_retain(ios_arg(r, 5));
    r[0] = obj;
}
static void cg_bitmap_dealloc(ios_reg *r)
{
    struct cg_bitmap *ctx = gp(r[0]);
    if (ctx->owned) ios_free(ctx->data);
    ios_objc_release(NULL, ctx->space);
    ios_free(r[0]-8);
}
/* Canonical component order is RGBA. The byte-order flag applies to
 * the entire 32-bit pixel after positioning its alpha component. */
static unsigned cg_channel(unsigned format, unsigned c)
{
    unsigned a = format & 31;
    if (a == 2 || a == 4 || a == 6) c = (c+1)&3;
    return (format & 0x7000) == 0x2000 ? 3-c : c;
}
static void cg_draw_image(ios_reg *r)
{
    if (!r[0] || !ios_arg(r, 5)) return;
    struct cg_bitmap *ctx = gp(r[0]);
    struct cg_image *img = gp(ios_arg(r, 5));
    float x = fval(r[1]), y = fval(r[2]), w = fval(r[3]), h = fval(ios_arg(r, 4));
    if (!(w > 0 && h > 0) || img->pixel_bits != 32 || img->component_bits != 8) return;
    const unsigned char *src = gp(img->decoded ? img->decoded : ((struct cg_provider *)gp(img->provider))->data);
    unsigned char *dst = gp(ctx->data);
    unsigned sc[4], dc[4];
    for (unsigned i=0; i<4; i++) { sc[i]=cg_channel(img->bitmap,i); dc[i]=cg_channel(ctx->format,i); }
    float top = ctx->h-y-h;
    unsigned left = fminf(ctx->w,fmaxf(0,ceilf(x-0.5f)));
    unsigned right = fminf(ctx->w,fmaxf(0,ceilf(x+w-0.5f)));
    unsigned first = fminf(ctx->h,fmaxf(0,ceilf(top-0.5f)));
    unsigned end = fminf(ctx->h,fmaxf(0,ceilf(top+h-0.5f)));
    if (left >= right || first >= end) return;
    /* The JPEG decoder emits opaque RGBA. An unscaled draw into the same
     * component order has no blending or sampling work. */
    if (img->decoded && w == img->w && h == img->h && x == floorf(x) &&
        top == floorf(top) && !memcmp(sc, dc, sizeof sc)) {
        size_t span = (size_t)(right-left)*4;
        const unsigned char *from = src + (size_t)(first-top)*img->stride + (size_t)(left-x)*4;
        unsigned char *to = dst + (size_t)first*ctx->stride + (size_t)left*4;
        for (unsigned row=first; row<end; row++) {
            memcpy(to, from, span);
            to += ctx->stride;
            from += img->stride;
        }
        return;
    }
    unsigned sa = img->bitmap & 31, da = ctx->format & 31;
    for (unsigned row=first; row<end; row++) {
        unsigned sy = fminf(img->h-1,(row+0.5f-top)*img->h/h);
        for (unsigned col=left; col<right; col++) {
            unsigned sx = fminf(img->w-1,(col+0.5f-x)*img->w/w);
            const unsigned char *s = src + sy*img->stride + sx*4;
            unsigned char *d = dst + row*ctx->stride + col*4;
            unsigned alpha = sa >= 1 && sa <= 4 ? s[sc[3]] : 255;
            for (unsigned i=0; i<3; i++) {
                unsigned v = s[sc[i]];
                if (sa==3 || sa==4) v = (v*alpha+127)/255;
                unsigned out = v + (d[dc[i]]*(255-alpha)+127)/255;
                d[dc[i]] = out > 255 ? 255 : out;
            }
            d[dc[3]] = da>=5 ? 255 : alpha+(d[dc[3]]*(255-alpha)+127)/255;
        }
    }
}

static void cg_image_dealloc(ios_reg *r)
{
    struct cg_image *img = gp(r[0]);
    if (img->decoded) ios_free(img->decoded);
    ios_objc_release(NULL, img->colorspace);
    ios_objc_release(NULL, img->provider);
    ios_free(r[0] - (ios_guest64 ? 16u : 8u));
}
static void cg_image_width(ios_reg *r) { r[0] = r[0] ? ((struct cg_image *)gp(r[0]))->w : 0; }
static void cg_image_height(ios_reg *r) { r[0] = r[0] ? ((struct cg_image *)gp(r[0]))->h : 0; }
static void cg_release(ios_reg *r) { ios_objc_release(r, r[0]); }

/* ---- system services with no device behind them: reachability, keychain, audio session ------------------- */

static void sys_reachability_create(ios_reg *r)
{
    static ios_va ref;
    if (!ref) ref = ios_objc_new_object(ios_objc_class("NSObject"), 0);
    r[0] = ref;
}
static void sys_reachability_flags(ios_reg *r)      /* (ref, flags*): offline */
{
    ios_wr32(r[1], 0);
    r[0] = 1;
}
static void sys_true(ios_reg *r) { r[0] = 1; }
static void sys_noerr(ios_reg *r) { r[0] = 0; }
static void sys_sec_not_found(ios_reg *r) { r[0] = (ios_va)-25300; }
static void sys_audio_get_property(ios_reg *r)      /* AudioSessionGetProperty(id, size*, data*) */
{
    if (r[1] && r[2]) {
        ios_va n = ios_rd32(r[1]);
        for (ios_va i = 0; i < n; i += 4) ios_wr32(r[2] + i, 0);
    }
    r[0] = 0;
}
static void sys_cc_md5(ios_reg *r)                  /* (data, len, md) */
{
    static const ios_va K[64] = {
        0xd76aa478,0xe8c7b756,0x242070db,0xc1bdceee,0xf57c0faf,0x4787c62a,0xa8304613,0xfd469501,0x698098d8,0x8b44f7af,
        0xffff5bb1,0x895cd7be,0x6b901122,0xfd987193,0xa679438e,0x49b40821,0xf61e2562,0xc040b340,0x265e5a51,0xe9b6c7aa,
        0xd62f105d,0x02441453,0xd8a1e681,0xe7d3fbc8,0x21e1cde6,0xc33707d6,0xf4d50d87,0x455a14ed,0xa9e3e905,0xfcefa3f8,
        0x676f02d9,0x8d2a4c8a,0xfffa3942,0x8771f681,0x6d9d6122,0xfde5380c,0xa4beea44,0x4bdecfa9,0xf6bb4b60,0xbebfbc70,
        0x289b7ec6,0xeaa127fa,0xd4ef3085,0x04881d05,0xd9d4d039,0xe6db99e5,0x1fa27cf8,0xc4ac5665,0xf4292244,0x432aff97,
        0xab9423a7,0xfc93a039,0x655b59c3,0x8f0ccc92,0xffeff47d,0x85845dd1,0x6fa87e4f,0xfe2ce6e0,0xa3014314,0x4e0811a1,
        0xf7537e82,0xbd3af235,0x2ad7d2bb,0xeb86d391 };
    static const uint8_t S[64] = { 7,12,17,22,7,12,17,22,7,12,17,22,7,12,17,22, 5,9,14,20,5,9,14,20,5,9,14,20,5,9,14,20,
                                   4,11,16,23,4,11,16,23,4,11,16,23,4,11,16,23, 6,10,15,21,6,10,15,21,6,10,15,21,6,10,15,21 };
    ios_va len = r[1], out = r[2], ret = out;
    const uint8_t *in = gp(r[0]);
    size_t total = ((size_t)len + 8) / 64 * 64 + 64;
    uint8_t *m = calloc(total, 1);
    memcpy(m, in, len);
    m[len] = 0x80;
    uint64_t bits = (uint64_t)len * 8;
    memcpy(m + total - 8, &bits, 8);
    ios_va a0 = 0x67452301, b0 = 0xefcdab89, c0 = 0x98badcfe, d0 = 0x10325476;
    for (size_t off = 0; off < total; off += 64) {
        ios_va w[16], a = a0, b = b0, c = c0, d = d0;
        memcpy(w, m + off, 64);
        for (int i = 0; i < 64; i++) {
            ios_va f, g;
            if (i < 16) { f = (b & c) | (~b & d); g = (ios_va)i; }
            else if (i < 32) { f = (d & b) | (~d & c); g = (5u * i + 1) & 15; }
            else if (i < 48) { f = b ^ c ^ d; g = (3u * i + 5) & 15; }
            else { f = c ^ (b | ~d); g = (7u * i) & 15; }
            f += a + K[i] + w[g];
            a = d; d = c; c = b;
            b += (f << S[i]) | (f >> (32 - S[i]));
        }
        a0 += a; b0 += b; c0 += c; d0 += d;
    }
    free(m);
    memcpy(gp(out), &a0, 4); memcpy((uint8_t *)gp(out) + 4, &b0, 4);
    memcpy((uint8_t *)gp(out) + 8, &c0, 4); memcpy((uint8_t *)gp(out) + 12, &d0, 4);
    r[0] = ret;
}

/* ---- UIApplicationMain ---------------------------------------------------------------------------------------- */


/* ---- touches: pointer events from the window become UITouch / UIEvent sent to the touched view -------------------- */
extern int arm_exec_touch_poll(int *action, float *x, float *y);
extern void arm_exec_pause_poll(void);          /* the host window's events (mouse, menu, close), pumped once per frame as on Android */
extern void arm_exec_host_fb_size(int *w, int *h);

/* UITouch / UIEvent state, after the isa */
struct touch_state { double x, y, prev_x, prev_y, timestamp; ios_va phase, tap_count, view; };
struct event_state { ios_va touches; };
#define TS(t) ((struct touch_state *)gp((t) + STATE_AT))
#define ES(e) ((struct event_state *)gp((e) + STATE_AT))
static ios_va the_touch, the_event, last_tap_ms_x, tap_count;
static double last_down_time;
static float last_down_x, last_down_y;

static void touch_point(ios_reg *r, int previous)           /* -locationInView: in the view's own space */
{
    struct touch_state *t = TS(r[0]);
    double x = previous ? t->prev_x : t->x, y = previous ? t->prev_y : t->y;
    ios_va target = ios_guest64 ? r[2] : r[2];
    for (ios_va view = target; view && view != the_window; view = VS(view)->superview) {
        x -= VS(view)->x; y -= VS(view)->y;
    }
    pair_ret(r, x, y);
}
static void touch_location(ios_reg *r) { touch_point(r, 0); }
static void touch_previous(ios_reg *r) { touch_point(r, 1); }
static void touch_phase(ios_reg *r) { r[0] = TS(r[0])->phase; }
static void touch_tapCount(ios_reg *r) { r[0] = TS(r[0])->tap_count; }
static void touch_view(ios_reg *r) { r[0] = TS(r[0])->view; }
static void touch_timestamp(ios_reg *r) { ios_ret_double(r, TS(r[0])->timestamp); }
static void event_allTouches(ios_reg *r) { r[0] = ES(r[0])->touches; }

static int view_contains(ios_va view, double x, double y)
{
    struct view_state *s = VS(view);
    return x >= 0 && y >= 0 && x < s->w && y < s->h;
}
static void view_pointInside(ios_reg *r) { r[0] = view_contains(r[0], cg_arg(r, 0, 2), cg_arg(r, 1, 3)); }
/* The deepest visible, interactive view under a point given in the view's own space. */
static ios_va hit_view(ios_va view, double x, double y)
{
    struct view_state *s = VS(view);
    if ((s->flags & 6) || !view_contains(view, x, y)) return 0;
    for (ios_va n = s->subviews ? ns_array_count(s->subviews) : 0; n; n--) {
        ios_va sub = ns_array_at(s->subviews, n - 1);
        ios_va hit = hit_view(sub, x - VS(sub)->x, y - VS(sub)->y);
        if (hit) return hit;
    }
    return view;
}
static void view_hitTest(ios_reg *r) { r[0] = hit_view(r[0], cg_arg(r, 0, 2), cg_arg(r, 1, 3)); }

/* LUNARIA_IOS_TAPS="seconds:x:y;..." (surface pixels): scripted taps for unattended runs. */
/* LUNARIA_IOS_SWIPES="seconds:x:y:x2:y2;...": a press that travels from (x,y) to (x2,y2) over 0.3 s. */
static int scripted_swipe(int *action, float *x, float *y)
{
    static int parsed, count, step[8];
    static double at[8], start;
    static float p[8][4];
    if (!parsed) {
        parsed = 1;
        const char *e = getenv("LUNARIA_IOS_SWIPES");
        while (e && *e && count < 8) {
            int used = 0;
            if (sscanf(e, "%lf:%f:%f:%f:%f%n", &at[count], &p[count][0], &p[count][1], &p[count][2], &p[count][3], &used) < 5) break;
            count++;
            e += used;
            if (*e == ';') e++;
        }
        start = now();
    }
    double t = now() - start;
    for (int i = 0; i < count; i++) {
        double dt = t - at[i];
        if (dt < 0 || step[i] > 4) continue;
        static const double when[5] = { 0, 0.1, 0.2, 0.3, 0.35 };
        if (dt < when[step[i]]) continue;
        int s = step[i]++;
        float f = s == 0 ? 0 : s < 4 ? s / 3.0f : 1;
        *x = p[i][0] + (p[i][2] - p[i][0]) * f;
        *y = p[i][1] + (p[i][3] - p[i][1]) * f;
        *action = s == 0 ? 0 : s < 4 ? 2 : 1;
        return 1;
    }
    return 0;
}

static int scripted_pointer(int *action, float *x, float *y)
{
    if (scripted_swipe(action, x, y)) return 1;
    static double start;
    static int parsed, count, phase[16];
    static double at[16];
    static float tx[16], ty[16];
    if (!parsed) {
        parsed = 1;
        const char *e = getenv("LUNARIA_IOS_TAPS");
        while (e && *e && count < 16) {
            double s; float px, py; int used = 0;
            if (sscanf(e, "%lf:%f:%f%n", &s, &px, &py, &used) < 3) break;
            at[count] = s; tx[count] = px; ty[count] = py; count++;
            e += used;
            if (*e == ';') e++;
        }
        start = now();
    }
    double t = now() - start;
    for (int i = 0; i < count; i++) {
        if (phase[i] == 0 && t >= at[i]) { phase[i] = 1; *action = 0; *x = tx[i]; *y = ty[i]; return 1; }
        if (phase[i] == 1 && t >= at[i] + 0.12) { phase[i] = 2; *action = 1; *x = tx[i]; *y = ty[i]; return 1; }
    }
    return 0;
}

static void dispatch_pointers(void)
{
    arm_exec_pause_poll();
    int action;
    float x, y;
    int fw = 0, fh = 0;
    while (arm_exec_touch_poll(&action, &x, &y) || scripted_pointer(&action, &x, &y)) {
        if (getenv("LUNARIA_TRACE_IOS_TOUCH")) fprintf(stderr,"[touch] action=%d x=%g y=%g window=%#" PRIx64 "\n",action,x,y,the_window);
        if (!the_window) continue;
        arm_exec_host_fb_size(&fw, &fh);
        float px = fw ? x * SCREEN_W / (float)fw : x, py = fh ? y * SCREEN_H / (float)fh : y;
        if (!the_touch) {
            the_touch = ios_objc_new_object(ios_objc_class("UITouch"), 0);
            the_event = ios_objc_new_object(ios_objc_class("UIEvent"), 0);
            ios_va set = ns_set();
            ios_objc_retain(set);
            ns_set_add(set, the_touch);
            ES(the_event)->touches = set;
        }
        struct touch_state *t = TS(the_touch);
        const char *name;
        ios_va phase;
        double now_s = now();
        if (action == 0) {
            name = "touchesBegan:withEvent:"; phase = 0;
            tap_count = (now_s - last_down_time < 0.3 && fabsf(px - last_down_x) < 20 && fabsf(py - last_down_y) < 20) ? tap_count + 1 : 1;
            last_down_time = now_s; last_down_x = px; last_down_y = py;
            t->prev_x = px; t->prev_y = py;
        } else {
            name = action == 2 ? "touchesMoved:withEvent:" : action == 1 ? "touchesEnded:withEvent:" : "touchesCancelled:withEvent:";
            phase = action == 2 ? 1 : action == 1 ? 3 : 4;
            t->prev_x = t->x; t->prev_y = t->y;
        }
        t->x = px; t->y = py;
        t->phase = phase;
        t->tap_count = tap_count;
        t->timestamp = now_s;
        ios_va sel = ios_objc_sel(name);
        ios_va view = action == 0 ? hit_view(the_window, px, py) : t->view;
        t->view = view;
        while (view && !ios_objc_imp(view,sel)) view = VS(view)->superview;
        if (getenv("LUNARIA_TRACE_IOS_TOUCH")) fprintf(stderr,"[touch] %s to %s\n",name,view ? ios_objc_class_name(ios_objc_isa(view)) : "(none)");
        if (view) {
            defer_send_sel(view, sel, ES(the_event)->touches, the_event);
            return; /* Deliver this phase before updating the UITouch for the next event. */
        }
    }
}

/* The main thread's runner: pops queued calls, otherwise runs timers and layout and yields. */
extern void arm_exec_a32_image_yield(void);
static double quit_at;
static ios_va last_fn;
static void ui_next(ios_reg *r)
{
    if (active_selector.ticket) {
        completed_ticket = active_selector.ticket;
        ios_objc_release(NULL, active_selector.a0);
        ios_objc_release(NULL, active_selector.a2);
        active_selector.ticket = 0;
    }
    if (!call_desc) call_desc = ios_host_data_alloc(80);
    else if (getenv("LUNARIA_TRACE_IOS_CALLS") && last_fn) fprintf(stderr, "[defer] returned %#llx\n", (unsigned long long)ios_rdp(call_desc + 7 * W));
    for (;;) {
        if (application_state == 1 && call_head == activation_index) application_state = 0;
        struct pending *c = take_call();
        if (c) {
            last_fn = c->fn;
            if (c->ticket) active_selector = *c;
            ios_va words[7] = { c->fn, c->a0, c->a1, c->a2, c->a3, 0, 0 };
            for (unsigned i = 0; i < 7; i++) ios_wrp(call_desc + i * (ios_guest64 ? 8 : 4), words[i]);
            r[0] = call_desc;
            return;
        }
        call_head = call_tail = 0;
        if (quit_requested || ios_objc_failed() || ios_host_stopped() || (quit_at && now() >= quit_at)) {
            ios_host_jump(0xffffffffu);                 /* the process ends */
            r[0] = 0;
            return;
        }
        r[0] = ios_dispatch_next();
        if (r[0]) return;
        defaults_save();
        connection_pump(runloop_for_thread(0), "NSDefaultRunLoopMode");
        device_orientation_pump();
        dispatch_pointers();
        run_layout();
        layers_flush_display();
        double wait = fire_due();
        ios_audio_pump();
        if (call_head != call_tail) continue;
        if (wait > 0.002) usleep(200);
        arm_exec_a32_image_yield();
        r[0] = 0;
        return;
    }
}


/* ---- scenes: iOS 13+ connects a scene (and so a window) after launching when the delegate vends a configuration ----- */

enum { SCENE_A, SCENE_B, SCENE_C, SCENE_D, SCENE_SLOTS };      /* four retained words in a scene object */
static ios_va scene_slot(ios_va obj, unsigned i) { return ios_rdp(obj + (1 + i) * W); }
static void scene_set(ios_va obj, unsigned i, ios_va value)
{
    ios_objc_retain(value);
    ios_objc_release(NULL, scene_slot(obj, i));
    ios_wrp(obj + (1 + i) * W, value);
}
static void scene_get_a(ios_reg *r) { r[0] = scene_slot(r[0], SCENE_A); }
static void scene_get_b(ios_reg *r) { r[0] = scene_slot(r[0], SCENE_B); }
static void scene_get_c(ios_reg *r) { r[0] = scene_slot(r[0], SCENE_C); }
static void scene_get_d(ios_reg *r) { r[0] = scene_slot(r[0], SCENE_D); }
static void scene_set_a(ios_reg *r) { scene_set(r[0], SCENE_A, r[2]); }
static void scene_set_b(ios_reg *r) { scene_set(r[0], SCENE_B, r[2]); }
static void scene_set_c(ios_reg *r) { scene_set(r[0], SCENE_C, r[2]); }
static void scene_set_d(ios_reg *r) { scene_set(r[0], SCENE_D, r[2]); }
static void scene_config_new(ios_reg *r)            /* +configurationWithName:sessionRole: */
{
    ios_va obj = ios_objc_new_object(r[0], 0);
    scene_set(obj, SCENE_A, r[2]);
    scene_set(obj, SCENE_B, r[3]);
    r[0] = ios_objc_autorelease(obj);
}
static void scene_config_init(ios_reg *r)           /* -initWithName:sessionRole: */
{
    scene_set(r[0], SCENE_A, r[2]);
    scene_set(r[0], SCENE_B, r[3]);
}
static void scene_screen(ios_reg *r) { ios_reg a[1] = { 0 }; screen_main(a); r[0] = a[0]; }
static void scene_status_bar(ios_reg *r) { static ios_va manager; r[0] = singleton(&manager, "UIStatusBarManager"); }
static void status_bar_frame(ios_reg *r) { rect_ret(r, 0, 0, 0, 0); }
static void scene_windows(ios_reg *r) { r[0] = ns_array(); }
static void scene_activation(ios_reg *r) { r[0] = 0; }                      /* UISceneActivationStateForegroundActive */
static void scene_zero(ios_reg *r) { r[0] = 0; }

/* Connect the app's one scene as UIKit does after launching: ask the delegate for a configuration, build the
 * scene and its delegate, then bring the scene to the foreground. */
static void connect_scene(ios_reg *r)
{
    (void)r;
    ios_va app = singleton(&the_app, "UIApplication");
    ios_va session = ios_objc_new_object(ios_objc_class("UISceneSession"), 0);
    ios_va options = ios_objc_new_object(ios_objc_class("UISceneConnectionOptions"), 0);
    scene_set(session, SCENE_C, ns_string("UIWindowSceneSessionRoleApplication"));
    scene_set(session, SCENE_D, ns_string("00000000-0000-0000-0000-000000000003"));
    ios_va config = ios_objc_send(the_delegate, "application:configurationForConnectingSceneSession:options:", app, session, options);
    if (!config) return;
    ios_va delegate_class = scene_slot(config, SCENE_C), scene_class = scene_slot(config, SCENE_D);
    ios_va scene = ios_objc_new_object(scene_class ? scene_class : ios_objc_class("UIWindowScene"), 0);
    scene_set(session, SCENE_A, scene);
    scene_set(session, SCENE_B, config);
    scene_set(scene, SCENE_B, session);
    if (!delegate_class) return;
    ios_va scene_delegate = ios_objc_send(ios_objc_send(delegate_class, "alloc", 0, 0, 0), "init", 0, 0, 0);
    scene_set(scene, SCENE_A, scene_delegate);
    ios_va cls = ios_objc_isa(scene_delegate);
    if (ios_objc_responds(cls, ios_objc_sel("scene:willConnectToSession:options:")))
        ios_objc_send(scene_delegate, "scene:willConnectToSession:options:", scene, session, options);
    ios_reg args[] = { 0 };
    (void)args;
    if (ios_objc_responds(cls, ios_objc_sel("sceneWillEnterForeground:")))
        ios_objc_send(scene_delegate, "sceneWillEnterForeground:", scene, 0, 0);
    if (ios_objc_responds(cls, ios_objc_sel("sceneDidBecomeActive:")))
        ios_objc_send(scene_delegate, "sceneDidBecomeActive:", scene, 0, 0);
}

/* UIKit tells the app about its lifecycle through notifications as well as delegate calls. */
static void post_lifecycle(ios_reg *r)
{
    static const char *const names[] = { "UIApplicationDidFinishLaunchingNotification", "UIApplicationWillEnterForegroundNotification",
                                         "UIApplicationDidBecomeActiveNotification" };
    ios_reg args[] = { 0 };
    center_default(args);
    center_deliver(args[0], ns_string(names[r[0] < 3 ? r[0] : 0]), singleton(&the_app, "UIApplication"), 0);
    r[0] = 0;
}
static void f_UIApplicationMain(ios_reg *r)         /* (argc, argv, principalClassName, delegateClassName) */
{
    ios_va app = singleton(&the_app, "UIApplication");
    char *dname = r[3] ? ns_utf8(r[3]) : NULL;
    ios_va dcls = dname ? ios_objc_class(dname) : 0;
    if (dcls) {
        the_delegate = ios_objc_send(ios_objc_send(dcls, "alloc", 0, 0, 0), "init", 0, 0, 0);
        fprintf(stderr, "[ios] app delegate %s=%#llx\n", dname, (unsigned long long)the_delegate);
    } else fprintf(stderr, "[ios] no app delegate class '%s'\n", dname ? dname : "(nil)");
    free(dname);
    if (the_delegate) {
        ios_va cls = ios_objc_isa(the_delegate);
        if (ios_objc_responds(cls, ios_objc_sel("application:didFinishLaunchingWithOptions:")))
            defer_send(the_delegate, "application:didFinishLaunchingWithOptions:", app, ns_dict());
        else if (ios_objc_responds(cls, ios_objc_sel("applicationDidFinishLaunching:")))
            defer_send(the_delegate, "applicationDidFinishLaunching:", app, 0);
        defer_call(ios_host_make_stub(post_lifecycle), 0, 0, 0, 0);
        if (ios_objc_responds(cls, ios_objc_sel("application:configurationForConnectingSceneSession:options:")))
            defer_call(ios_host_make_stub(connect_scene), 0, 0, 0, 0);
        defer_call(ios_host_make_stub(post_lifecycle), 1, 0, 0, 0);
        activation_index = call_tail;
        if (ios_objc_responds(cls, ios_objc_sel("applicationDidBecomeActive:")))
            defer_send(the_delegate, "applicationDidBecomeActive:", app, 0);
        defer_call(ios_host_make_stub(post_lifecycle), 2, 0, 0, 0);
    }
    const char *limit = getenv("LUNARIA_IOS_SECONDS");
    quit_at = limit ? now() + atof(limit) : 0;
    ios_audio_init();
    /* The rest of the process is the runner: never returns here. */
    ios_host_jump(ios_host_runner_code(ui_next));
}

/* URL loading shares the offline network state exposed by reachability. */
struct url_connection { ios_va isa, request, delegate, state; };
struct url_error { ios_va isa, domain, code; };
static void connection_complete(ios_reg *r)
{
    ios_va obj=r[0];
    struct url_connection *c=gp(obj);
    if (c->state==3) {
        c->state=2;
        const char *sel="connection:didFailWithError:";
        if (ios_objc_responds(ios_objc_isa(c->delegate),ios_objc_sel(sel))) {
            ios_va error=ios_objc_new_object(ios_objc_class("NSError"),0);
            struct url_error *e=gp(error);
            e->domain=ios_objc_retain(ns_string("NSURLErrorDomain")); e->code=(ios_va)-1009;
            ios_objc_send(c->delegate,sel,obj,error,0);
            ios_objc_release(NULL,error);
        }
    }
    ios_objc_release(NULL,c->delegate); c->delegate=0;
    ios_objc_release(NULL,obj);
}
struct connection_source {
    struct connection_source *next;
    ios_va connection, loop;
    char mode[];
};
static struct connection_source *connection_sources;
static void connection_schedule(ios_reg *r)
{
    if (!r[2] || !r[3]) return;
    char *mode=ns_utf8(r[3]);
    for (struct connection_source *s=connection_sources; s; s=s->next)
        if (s->connection==r[0] && s->loop==r[2] && !strcmp(s->mode,mode)) { free(mode); return; }
    struct connection_source *s=malloc(sizeof *s+strlen(mode)+1);
    if (s) {
        s->next=connection_sources; connection_sources=s;
        s->connection=r[0]; s->loop=ios_objc_retain(r[2]);
        strcpy(s->mode,mode);
    }
    free(mode);
}
static void connection_remove(ios_va obj, ios_va loop, const char *mode)
{
    struct connection_source **link=&connection_sources;
    while (*link) {
        struct connection_source *s=*link;
        if (s->connection!=obj || (loop && (loop!=s->loop || strcmp(mode,s->mode)))) {
            link=&s->next; continue;
        }
        *link=s->next;
        ios_objc_release(NULL,s->loop); free(s);
    }
}
static void connection_unschedule(ios_reg *r)
{
    char *mode=ns_utf8(r[3]);
    connection_remove(r[0],r[2],mode);
    free(mode);
}
static void connection_pump(ios_va loop, const char *mode)
{
    for (struct connection_source *s=connection_sources; s; s=s->next) {
        struct url_connection *c=gp(s->connection);
        if (c->state!=1 || s->loop!=loop ||
            (strcmp(s->mode,mode) && strcmp(s->mode,"NSRunLoopCommonModes"))) continue;
        c->state=3;
        defer_call(ios_host_make_stub(connection_complete),s->connection,0,0,0);
    }
}
static void connection_start(ios_reg *r)
{
    struct url_connection *c=gp(r[0]);
    if (c->state) return;
    c->state=1;
    ios_objc_retain(r[0]);
    for (struct connection_source *s=connection_sources; s; s=s->next)
        if (s->connection==r[0]) return;
    ios_reg args[]={r[0],0,runloop_for_thread(current_tid()),ns_string("NSDefaultRunLoopMode")};
    connection_schedule(args);
}
static void connection_init(ios_reg *r)
{
    struct url_connection *c=gp(r[0]);
    c->request=ios_objc_retain(r[2]); c->delegate=ios_objc_retain(r[3]);
    if ((uint8_t)ios_rd32(r[13])) connection_start(r);
}
static void connection_cancel(ios_reg *r)
{
    struct url_connection *c=gp(r[0]);
    ios_va old=c->state;
    c->state=2;
    connection_remove(r[0],0,NULL);
    if (old==1) ios_objc_release(NULL,r[0]);
}
static void connection_dealloc(ios_reg *r)
{
    struct url_connection *c=gp(r[0]);
    connection_remove(r[0],0,NULL);
    ios_objc_release(NULL,c->request); ios_objc_release(NULL,c->delegate);
    ios_free(r[0]-8);
}
static void fm_attributes(ios_reg *r)             /* -attributesOfItemAtPath:error: */
{
    char *path=ns_utf8(r[2]), host[2048];
    struct stat st;
    int missing=stat(ios_host_path(path,host,sizeof host),&st);
    free(path);
    if (missing) {
        if (r[3]) {
            ios_va obj=ios_objc_new_object(ios_objc_class("NSError"),0);
            struct url_error *e=gp(obj);
            e->domain=ios_objc_retain(ns_string("NSCocoaErrorDomain"));
            e->code=260;
            ios_wrp(r[3],ios_objc_autorelease(obj));
        }
        r[0]=0;
        return;
    }
    ios_va dict=ns_dict();
    ns_dict_set(dict,ns_string("NSFileSize"),ns_number_int((int64_t)st.st_size));
    ns_dict_set(dict,ns_string("NSFileType"),ns_string(S_ISDIR(st.st_mode) ? "NSFileTypeDirectory" : S_ISLNK(st.st_mode) ? "NSFileTypeSymbolicLink" : "NSFileTypeRegular"));
    ns_dict_set(dict,ns_string("NSFilePosixPermissions"),ns_number_int(st.st_mode & 07777));
    ns_dict_set(dict,ns_string("NSFileModificationDate"),ns_date((double)st.st_mtime-978307200.0));
    ns_dict_set(dict,ns_string("NSFileCreationDate"),ns_date((double)st.st_ctime-978307200.0));
    r[0]=dict;
}
static void fm_volume(ios_reg *r)
{
    static const char *const keys[]={"NSFileSystemSize","NSFileSystemFreeSize","NSFileSystemNumber",
                                     "NSFileSystemNodes","NSFileSystemFreeNodes"};
    char *path=ns_utf8(r[2]);
    uint64_t values[5];
    int result=ios_volume_attributes(path,values);
    free(path);
    if (result) {
        if (r[3]) {
            ios_va obj=ios_objc_new_object(ios_objc_class("NSError"),0);
            struct url_error *e=gp(obj);
            e->domain=ios_objc_retain(ns_string("NSCocoaErrorDomain"));
            e->code=result==-2 ? 260 : result==-13 ? 257 : 256;
            ios_wr32(r[3],ios_objc_autorelease(obj));
        }
        r[0]=0;
        return;
    }
    ios_va dict=ns_dict();
    for (size_t i=0;i<sizeof keys/sizeof *keys;i++) ns_dict_set(dict,ns_string(keys[i]),ns_number_int(values[i]));
    r[0]=dict;
}
static void fm_remove(ios_reg *r)
{
    char *path=ns_utf8(r[2]);
    int result=ios_remove_item(path);
    free(path);
    if (result && r[3]) {
        ios_va error=ios_objc_new_object(ios_objc_class("NSError"),0);
        struct url_error *e=gp(error);
        e->domain=ios_objc_retain(ns_string("NSCocoaErrorDomain"));
        switch (-result) {
        case 2: e->code=4; break;
        case 1: case 13: e->code=513; break;
        case 30: e->code=642; break;
        default: e->code=512; break;
        }
        ios_wr32(r[3],ios_objc_autorelease(error));
    }
    r[0]=result==0;
}
static void error_code(ios_reg *r) { r[0]=((struct url_error *)gp(r[0]))->code; }
static void error_domain(ios_reg *r) { r[0]=((struct url_error *)gp(r[0]))->domain; }
static void error_dealloc(ios_reg *r)
{
    ios_objc_release(NULL,((struct url_error *)gp(r[0]))->domain);
    ios_free(r[0]-8);
}
struct pasteboard {
    struct pasteboard *next;
    ios_va obj;
    char *name, *file;
    plist_t values;
};
static struct pasteboard *boards;
static struct pasteboard *pasteboard_find(ios_va obj)
{
    for (struct pasteboard *b=boards; b; b=b->next) if (b->obj==obj) return b;
    return NULL;
}
static ios_va pasteboard_named(const char *name,int create)
{
    for (struct pasteboard *b=boards; b; b=b->next)
        if (!strcmp(b->name,name)) return b->obj;
    char *dir=g_build_filename(g_get_user_cache_dir(),"lunaria","ios","pasteboards",NULL);
    char *key=g_compute_checksum_for_string(G_CHECKSUM_SHA256,name,-1);
    char *file=g_build_filename(dir,key,NULL);
    g_free(key);
    if (create) g_mkdir_with_parents(dir,0700);
    g_free(dir);
    plist_t values=NULL;
    if (plist_read_from_file(file,&values,NULL)!=PLIST_ERR_SUCCESS ||
        plist_get_node_type(values)!=PLIST_DICT) {
        plist_free(values);
        if (!create) { g_free(file); return 0; }
        values=plist_new_dict();
    }
    struct pasteboard *b=calloc(1,sizeof *b);
    b->file=file; b->name=strdup(name); b->values=values;
    b->obj=ios_objc_new_object(ios_objc_class("UIPasteboard"),0);
    b->next=boards; boards=b;
    return b->obj;
}
static void board_named(ios_reg *r)
{
    if (!r[2]) { r[0]=0; return; }
    char *name=ns_utf8(r[2]);
    r[0]=pasteboard_named(name,(uint8_t)r[3]!=0);
    free(name);
}
static void board_general(ios_reg *r) { r[0]=pasteboard_named("com.apple.UIKit.pboard.general",1); }
static void board_data(ios_reg *r)
{
    struct pasteboard *b=pasteboard_find(r[0]);
    char *type=ns_utf8(r[2]);
    plist_t value=b ? plist_dict_get_item(b->values,type) : NULL;
    uint64_t n=0;
    const char *p=value ? plist_get_data_ptr(value,&n) : NULL;
    r[0]=p && n<=UINT32_MAX ? ns_data(p,n) : 0;
    free(type);
}
static void board_set_data(ios_reg *r)
{
    struct pasteboard *b=pasteboard_find(r[0]);
    if (!b || !r[3]) return;
    char *type=ns_utf8(r[3]);
    uint32_t n=0;
    const uint8_t *bytes=ns_data_bytes(r[2],&n);
    if (r[2]) plist_dict_set_item(b->values,type,plist_new_data((const char *)bytes,n));
    else plist_dict_remove_item(b->values,type);
    free(type);
    char *buf=NULL;
    if (plist_to_bin(b->values,&buf,&n)==PLIST_ERR_SUCCESS)
        g_file_set_contents(b->file,buf,n,NULL);
    plist_mem_free(buf);
}
/* ---- tables -------------------------------------------------------------------------------------------------------- */

/* ---- UIDocumentPickerViewController: the host has no file browser; LUNARIA_IOS_PICK names the file it "picks" ----- */

static ios_va picker_delegate(ios_va picker) { return ios_rdp(picker + W_); }
static void picker_init(ios_reg *r) { (void)r; }                                  /* the instance is the picker already */
static void picker_setDelegate(ios_reg *r) { ios_wrp(r[0] + W_, r[2]); }          /* weak, as UIKit's */
static void picker_delegate_get(ios_reg *r) { r[0] = picker_delegate(r[0]); }
/* Present: hand the delegate the chosen file's URL, or tell it the picker was cancelled. */
static void view_controller_present(ios_reg *r)
{
    ios_va picker = r[2];
    if (!picker || !ios_objc_is_kind_of(picker, "UIDocumentPickerViewController")) return;
    ios_va delegate = picker_delegate(picker);
    const char *path = getenv("LUNARIA_IOS_PICK");
    if (!delegate) return;
    ios_va cls = ios_objc_isa(delegate);
    if (path && *path) {
        ios_va name = ios_objc_send(ios_objc_class("NSString"), "stringWithUTF8String:", ios_strdup(path), 0, 0);
        ios_va url = ios_objc_send(ios_objc_class("NSURL"), "fileURLWithPath:", name, 0, 0);
        ios_va urls = ios_objc_send(ios_objc_class("NSArray"), "arrayWithObject:", url, 0, 0);
        if (ios_objc_responds(cls, ios_objc_sel("documentPicker:didPickDocumentsAtURLs:"))) {
            ios_objc_send(delegate, "documentPicker:didPickDocumentsAtURLs:", picker, urls, 0);
            return;
        }
        if (ios_objc_responds(cls, ios_objc_sel("documentPicker:didPickDocumentAtURL:"))) {
            ios_objc_send(delegate, "documentPicker:didPickDocumentAtURL:", picker, url, 0);
            return;
        }
    }
    if (ios_objc_responds(cls, ios_objc_sel("documentPickerWasCancelled:")))
        ios_objc_send(delegate, "documentPickerWasCancelled:", picker, 0, 0);
}

static const struct ios_method methods[] = {
    { "GCController", "+controllers", locale_preferredLanguages_empty },
    { "GCController", "+startWirelessControllerDiscoveryWithCompletionHandler:", nop },
    { "GCController", "+stopWirelessControllerDiscovery", nop },
    { "UITouch", "-locationInView:", touch_location },
    { "UITouch", "-previousLocationInView:", touch_previous },
    { "UITouch", "-phase", touch_phase },
    { "UITouch", "-tapCount", touch_tapCount },
    { "UITouch", "-view", touch_view },
    { "UITouch", "-timestamp", touch_timestamp },
    { "UIEvent", "-allTouches", event_allTouches },
    { "NSObject", "-performSelectorOnMainThread:withObject:waitUntilDone:", perform_on_main },
    { "SKPaymentQueue", "+defaultQueue", payment_default },
    { "SKPaymentQueue", "+canMakePayments", ret_zero },
    { "SKPaymentQueue", "-transactions", payment_transactions },
    { "SKPaymentQueue", "-addTransactionObserver:", payment_add_observer },
    { "SKPaymentQueue", "-removeTransactionObserver:", payment_remove_observer },
    { "UIPasteboard", "+pasteboardWithName:create:", board_named },
    { "UIPasteboard", "+generalPasteboard", board_general },
    { "UIPasteboard", "-setPersistent:", nop }, /* deprecated and ignored since iOS 10 */
    { "UIPasteboard", "-dataForPasteboardType:", board_data },
    { "UIPasteboard", "-setData:forPasteboardType:", board_set_data },
    { "NSURLConnection", "-initWithRequest:delegate:startImmediately:", connection_init },
    { "NSURLConnection", "-scheduleInRunLoop:forMode:", connection_schedule },
    { "NSURLConnection", "-unscheduleFromRunLoop:forMode:", connection_unschedule },
    { "NSURLConnection", "-start", connection_start },
    { "NSURLConnection", "-cancel", connection_cancel },
    { "NSURLConnection", "-dealloc", connection_dealloc },
    { "NSError", "-code", error_code },
    { "NSError", "-domain", error_domain },
    { "NSError", "-dealloc", error_dealloc },
    { "NSThread", "+isMainThread", thread_is_main }, { "NSThread", "+currentThread", thread_current },
    { "NSThread", "+mainThread", thread_main }, { "NSThread", "-threadDictionary", thread_dictionary },
    { "NSThread", "-name", thread_name }, { "NSThread", "-setName:", thread_set_name },
    { "NSThread", "-isMainThread", thread_is_main_instance }, { "NSThread", "-stackSize", thread_stack_size },
    { "NSThread", "-setStackSize:", thread_zero }, { "NSThread", "-setThreadPriority:", thread_zero },
    { "NSThread", "+sleepForTimeInterval:", thread_sleep },
    { "UIApplication", "+sharedApplication", app_shared },
    { "UIApplication", "-setApplicationSupportsShakeToEdit:", app_set_shake_to_edit },
    { "UIApplication", "-applicationSupportsShakeToEdit", app_shake_to_edit },
    { "UIApplication", "-setDelegate:", app_setDelegate },
    { "UIApplication", "-applicationState", app_state },
    { "UIApplication", "-delegate", app_delegate },
    { "UIApplication", "-keyWindow", app_keyWindow },
    { "UIApplication", "-statusBarOrientation", app_orientation },
    { "UIApplication", "-setStatusBarHidden:", app_set_bar_hidden },
    { "UIApplication", "-setStatusBarHidden:withAnimation:", app_set_bar_hidden },
    { "UIApplication", "-setStatusBarHidden:animated:", app_set_bar_hidden },
    { "UIApplication", "-isStatusBarHidden", app_bar_hidden },
    { "UIApplication", "-setStatusBarStyle:animated:", app_set_bar_style },
    { "UIApplication", "-setStatusBarStyle:", app_set_bar_style },
    { "UIApplication", "-statusBarStyle", app_bar_style },
    { "UIApplication", "-setIdleTimerDisabled:", nop },
    { "UIApplication", "-setStatusBarOrientation:", app_set_orientation },
    { "UIApplication", "-setStatusBarOrientation:animated:", app_set_orientation },
    { "UIApplication", "-registerForRemoteNotificationTypes:", nop },
    { "UIApplication", "-openURL:", ret_zero },
    { "UISceneConfiguration", "+configurationWithName:sessionRole:", scene_config_new },
    { "UISceneConfiguration", "-initWithName:sessionRole:", scene_config_init },
    { "UISceneConfiguration", "-name", scene_get_a }, { "UISceneConfiguration", "-role", scene_get_b },
    { "UISceneConfiguration", "-sessionRole", scene_get_b },
    { "UISceneConfiguration", "-delegateClass", scene_get_c }, { "UISceneConfiguration", "-setDelegateClass:", scene_set_c },
    { "UISceneConfiguration", "-sceneClass", scene_get_d }, { "UISceneConfiguration", "-setSceneClass:", scene_set_d },
    { "UISceneConfiguration", "-storyboard", scene_zero },
    { "UIScene", "-delegate", scene_get_a }, { "UIScene", "-setDelegate:", scene_set_a },
    { "UIScene", "-session", scene_get_b }, { "UIScene", "-activationState", scene_activation },
    { "UIWindowScene", "-statusBarManager", scene_status_bar }, { "UIStatusBarManager", "-statusBarFrame", status_bar_frame },
    { "UIStatusBarManager", "-isStatusBarHidden", scene_zero }, { "UIStatusBarManager", "-statusBarStyle", scene_zero },
    { "UIWindowScene", "-screen", scene_screen }, { "UIWindowScene", "-windows", scene_windows },
    { "UISceneSession", "-scene", scene_get_a }, { "UISceneSession", "-configuration", scene_get_b },
    { "UISceneSession", "-role", scene_get_c }, { "UISceneSession", "-persistentIdentifier", scene_get_d },
    { "UIScreen", "+mainScreen", screen_main },
    { "UIScreen", "-bounds", screen_bounds },
    { "UIScreen", "-applicationFrame", screen_bounds },
    { "UIScreen", "-scale", screen_scale },
    { "UIScreen", "-nativeScale", screen_scale },
    { "UIScreen", "-maximumFramesPerSecond", screen_max_fps },
    { "CMMotionManager", "-setAccelerometerUpdateInterval:", motion_set_accel_interval },
    { "CMMotionManager", "-accelerometerUpdateInterval", motion_accel_interval },
    { "UIView", "-safeAreaInsets", insets_zero },
    { "UIViewController", "-additionalSafeAreaInsets", insets_zero },
    { "UIScreen", "-traitCollection", trait_collection },
    { "UIView", "-traitCollection", trait_collection },
    { "UIViewController", "-traitCollection", trait_collection },
    { "UITraitCollection", "-displayScale", trait_scale },
    { "UITraitCollection", "-userInterfaceStyle", trait_light },
    { "UITraitCollection", "-userInterfaceIdiom", ret_zero },
    { "UITraitCollection", "-horizontalSizeClass", trait_regular },
    { "UITraitCollection", "-verticalSizeClass", trait_compact },
    { "UITraitCollection", "-forceTouchCapability", ret_zero },
    { "UITraitCollection", "-displayGamut", trait_light },
    { "UIAccelerometer", "+sharedAccelerometer", accelerometer_shared },
    { "UIAccelerometer", "-setUpdateInterval:", nop },
    { "UIAccelerometer", "-setDelegate:", nop },
    { "UIAccelerometer", "-delegate", ret_zero },
    { "UIAccelerometer", "-updateInterval", motion_accel_interval },
    { "UIDevice", "+currentDevice", device_current },
    { "UIDevice", "-systemVersion", device_systemVersion },
    { "UIDevice", "-setBatteryMonitoringEnabled:", device_set_battery_monitoring },
    { "UIDevice", "-isBatteryMonitoringEnabled", device_battery_monitoring },
    { "UIDevice", "-batteryLevel", device_battery_level },
    { "UIDevice", "-batteryState", ret_zero },
    /* A device without a proximity sensor always reports monitoring disabled. */
    { "UIDevice", "-setProximityMonitoringEnabled:", nop },
    { "UIDevice", "-isProximityMonitoringEnabled", ret_zero },
    { "UIDevice", "-proximityState", ret_zero },
    { "UIDevice", "-model", device_model }, { "UIDevice", "-localizedModel", device_model },
    { "UIDevice", "-systemName", device_systemName }, { "UIDevice", "-name", device_name },
    { "UIDevice", "-userInterfaceIdiom", device_idiom },
    { "UIDevice", "-beginGeneratingDeviceOrientationNotifications", device_begin_orientation },
    { "UIDevice", "-endGeneratingDeviceOrientationNotifications", device_end_orientation },
    { "UIDevice", "-orientation", device_orientation },
    { "NSString", "-compare:options:", str_compare_options },

    { "UIView", "+alloc", view_alloc },
    { "UIView", "+layerClass", view_layerClass },
    { "UIView", "-init", view_init },
    { "UIView", "-initWithFrame:", view_initWithFrame },
    { "UIView", "-frame", view_frame },
    { "UIView", "-convertRect:toView:", view_convertRect },
    { "UIView", "-convertRect:fromView:", view_convertRect },
    { "UIView", "-hitTest:withEvent:", view_hitTest },
    { "UIView", "-pointInside:withEvent:", view_pointInside },
    { "UIView", "-bounds", view_bounds },
    { "UIView", "-setFrame:", view_setFrame },
    { "UIView", "-autoresizesSubviews", view_autoresizes },
    { "UIView", "-setAutoresizesSubviews:", view_setAutoresizes },
    { "UIView", "-autoresizingMask", view_autoresizingMask },
    { "UIView", "-setAutoresizingMask:", view_setAutoresizingMask },
    { "UIView", "-addSubview:", view_addSubview },
    { "UIView", "-subviews", view_subviews },
    { "UIView", "-superview", view_superview },
    { "UIView", "-removeFromSuperview", view_removeFromSuperview },
    { "UIView", "-layer", view_layer },
    { "UIView", "-contentScaleFactor", view_scale },
    { "UIView", "-setContentScaleFactor:", view_setScale },
    { "UIView", "-clearsContextBeforeDrawing", view_clearsContext },
    { "UIView", "-setClearsContextBeforeDrawing:", view_setClearsContext },
    { "UIView", "-setOpaque:", nop },
    { "UIView", "-setHidden:", view_setHidden },
    { "UIView", "-isHidden", view_hidden },
    { "UIView", "-setAlpha:", nop },
    { "UIView", "-setBackgroundColor:", nop },
    { "UIView", "-setMultipleTouchEnabled:", nop },
    { "UIView", "-setNeedsLayout", view_setNeedsLayout },
    { "UIView", "-layoutIfNeeded", view_layoutIfNeeded },
    { "UIView", "-layoutSubviews", nop },
    { "UIView", "-becomeFirstResponder", ret_one },
    { "UIView", "-resignFirstResponder", ret_one },
    { "UIView", "-setDelegate:", nop },
    { "UIView", "-setEditable:", nop },
    { "UIView", "-setAutocapitalizationType:", nop },
    { "UIView", "-setAutocorrectionType:", nop },
    { "UIView", "-setKeyboardType:", nop },
    { "UIView", "-setUserInteractionEnabled:", view_setInteraction },
    { "UIView", "-isUserInteractionEnabled", view_interaction },
    { "UIImageView", "-setImage:", nop },
    { "UIImageView", "-initWithImage:", view_init },
    { "UIImage", "+imageNamed:", color_any },
    { "EAGLContext", "+alloc", eagl_alloc },
    { "EAGLContext", "-initWithAPI:", eagl_initWithAPI },
    { "EAGLContext", "+setCurrentContext:", eagl_setCurrent },
    { "EAGLContext", "+currentContext", eagl_current },
    { "EAGLContext", "-renderbufferStorage:fromDrawable:", eagl_renderbufferStorage },
    { "EAGLContext", "-presentRenderbuffer:", eagl_present },
    { "UIWindow", "-makeKeyAndVisible", window_makeKey },
    { "UIWindow", "-initWithWindowScene:", window_initWithScene },
    { "UIWindow", "-setRootViewController:", window_setRoot },
    { "UIViewController", "-interfaceOrientation", app_orientation },
    { "UIViewController", "-viewDidLoad", nop },
    { "UIViewController", "-viewWillAppear:", nop },
    { "UIViewController", "-viewDidAppear:", nop },
    { "UIViewController", "-viewWillDisappear:", nop },
    { "UIViewController", "-viewDidDisappear:", nop },
    { "UIViewController", "-didReceiveMemoryWarning", nop },
    { "UIViewController", "-presentViewController:animated:completion:", view_controller_present },
    { "UIDocumentPickerViewController", "-initWithDocumentTypes:inMode:", picker_init },
    { "UIDocumentPickerViewController", "-initForOpeningContentTypes:asCopy:", picker_init },
    { "UIDocumentPickerViewController", "-setDelegate:", picker_setDelegate },
    { "UIDocumentPickerViewController", "-delegate", picker_delegate_get },
    { "UIDocumentPickerViewController", "-setAllowsMultipleSelection:", nop },
    { "UIViewController", "-setModalPresentationStyle:", nop }, { "UIViewController", "-setModalTransitionStyle:", nop },
    { "UIViewController", "-dismissViewControllerAnimated:completion:", nop },
    { "UIViewController", "-presentModalViewController:animated:", nop },
    { "UIViewController", "-dismissModalViewControllerAnimated:", nop },
    { "UIViewController", "-setNeedsUpdateOfScreenEdgesDeferringSystemGestures", nop },
    { "UIViewController", "-setView:", vc_setView },
    { "UIViewController", "-view", vc_view },
    { "UIViewController", "-initWithNibName:bundle:", ret_self },
    { "CGContext", "-dealloc", cg_bitmap_dealloc },
    { "CGImage", "-dealloc", cg_image_dealloc },
    { "CGDataProvider", "-dealloc", cg_provider_dealloc },
    { "CALayer", "+layer", layer_new },
    { "CALayer", "-setDelegate:", layer_set_delegate },
    { "CALayer", "-delegate", layer_delegate },
    { "CALayer", "-display", layer_display },
    { "CALayer", "-setNeedsDisplay", layer_set_needs_display },
    { "CALayer", "-needsDisplay", layer_needs_display },
    { "CALayer", "-setNeedsDisplayOnBoundsChange:", layer_set_redraw_bounds },
    { "CALayer", "-needsDisplayOnBoundsChange", layer_redraw_bounds },
    { "CALayer", "-init", layer_init },
    { "CALayer", "-addSublayer:", layer_add },
    { "CALayer", "-removeFromSuperlayer", layer_remove },
    { "CALayer", "-superlayer", layer_parent },
    { "CALayer", "-sublayers", layer_children },
    { "CALayer", "-contents", layer_contents },
    { "CALayer", "-setContents:", layer_set_contents },
    { "CALayer", "-frame", layer_frame },
    { "CALayer", "-setFrame:", layer_set_frame },
    { "CALayer", "-bounds", layer_bounds },
    { "CALayer", "-setBounds:", layer_set_bounds },
    { "CALayer", "-setPosition:", layer_set_position },
    { "CALayer", "-setAnchorPoint:", layer_set_anchor },
    { "CALayer", "-setContentsGravity:", layer_set_gravity },
    { "CALayer", "-contentsGravity", layer_gravity },
    { "CALayer", "-setMinificationFilter:", layer_set_min_filter },
    { "CALayer", "-minificationFilter", layer_min_filter },
    { "CALayer", "-setMagnificationFilter:", layer_set_mag_filter },
    { "CALayer", "-magnificationFilter", layer_mag_filter },
    { "CALayer", "-setContentsScale:", layer_set_scale },
    { "CALayer", "-contentsScale", layer_scale },
    { "CALayer", "-setOpaque:", layer_set_opaque },
    { "CALayer", "-isOpaque", layer_opaque },
    { "CAEAGLLayer", "-setDrawableProperties:", nop },
    { "CAMetalLayer", "-setDevice:", metal_set_device }, { "CAMetalLayer", "-device", metal_device },
    { "CAMetalLayer", "-setPixelFormat:", metal_set_format }, { "CAMetalLayer", "-pixelFormat", metal_format },
    { "CAMetalLayer", "-setFramebufferOnly:", metal_set_fb_only }, { "CAMetalLayer", "-framebufferOnly", metal_fb_only },
    { "CAMetalLayer", "-setMaximumDrawableCount:", metal_set_max_drawables },
    { "CAMetalLayer", "-maximumDrawableCount", metal_max_drawables },
    { "CAMetalLayer", "-setDrawableSize:", metal_set_drawable_size }, { "CAMetalLayer", "-drawableSize", metal_drawable_size },
    { "CAMetalLayer", "-setPresentsWithTransaction:", nop }, { "CAMetalLayer", "-setColorspace:", nop },
    { "CAMetalLayer", "-setDisplaySyncEnabled:", nop }, { "CAMetalLayer", "-setAllowsNextDrawableTimeout:", nop },
    { "CAMetalLayer", "-setWantsExtendedDynamicRangeContent:", nop },
    { "UIColor", "+whiteColor", color_any },
    { "UIColor", "+blackColor", color_any },
    { "UIColor", "+clearColor", color_any },

    { "NSProcessInfo", "+processInfo", procinfo_shared }, { "NSProcessInfo", "-processName", procinfo_name },
    { "NSProcessInfo", "-arguments", procinfo_arguments }, { "NSProcessInfo", "-environment", procinfo_environment },
    { "NSProcessInfo", "-physicalMemory", procinfo_memory }, { "NSProcessInfo", "-processorCount", procinfo_cpus },
    { "NSProcessInfo", "-activeProcessorCount", procinfo_cpus }, { "NSProcessInfo", "-systemUptime", procinfo_uptime },
    { "NSProcessInfo", "-operatingSystemVersionString", procinfo_version_string }, { "NSProcessInfo", "-hostName", procinfo_hostname }, { "NSProcessInfo", "-operatingSystemVersion", procinfo_version },
    { "NSProcessInfo", "-isOperatingSystemAtLeastVersion:", procinfo_at_least },
    { "NSProcessInfo", "-isLowPowerModeEnabled", procinfo_zero }, { "NSProcessInfo", "-thermalState", procinfo_zero },
    { "NSProcessInfo", "-globallyUniqueString", procinfo_unique },
    { "NSBundle", "+mainBundle", bundle_main },
    { "NSBundle", "-executablePath", bundle_executable_path },
    { "NSBundle", "-bundlePath", bundle_path },
    { "NSBundle", "-infoDictionary", bundle_infoDictionary },
    { "NSBundle", "-objectForInfoDictionaryKey:", bundle_infoValue },
    { "NSBundle", "-privateFrameworksPath", bundle_privateFrameworksPath },
    { "NSBundle", "-sharedFrameworksPath", bundle_sharedFrameworksPath },
    { "NSBundle", "-builtInPlugInsPath", bundle_builtInPlugInsPath },
    { "NSBundle", "-bundleIdentifier", bundle_identifier },
    { "NSBundle", "+bundleForClass:", bundle_forClass },
    { "NSBundle", "-localizedStringForKey:value:table:", bundle_localizedString },
    { "NSUserDefaults", "+standardUserDefaults", defaults_standard },
    { "NSUserDefaults", "-objectForKey:", defaults_objectForKey },
    { "NSUserDefaults", "-integerForKey:", defaults_integerForKey },
    { "NSUserDefaults", "-setObject:forKey:", defaults_setObject },
    { "NSUserDefaults", "-removeObjectForKey:", defaults_remove },
    { "NSUserDefaults", "-synchronize", defaults_sync },
    { "NSDictionary", "+dictionaryWithContentsOfFile:", d_withContentsOfFile }, { "NSArray", "+arrayWithContentsOfFile:", a_withContentsOfFile },
    { "NSUserDefaults", "-boolForKey:", defaults_boolForKey }, { "NSUserDefaults", "-stringForKey:", defaults_objectForKey },
    { "NSUserDefaults", "-arrayForKey:", defaults_objectForKey }, { "NSUserDefaults", "-dictionaryForKey:", defaults_objectForKey },
    { "NSUserDefaults", "-dataForKey:", defaults_objectForKey },
    { "NSUserDefaults", "-setBool:forKey:", defaults_setBool }, { "NSUserDefaults", "-setInteger:forKey:", defaults_setInteger },
    { "NSUserDefaults", "-registerDefaults:", defaults_register },
    { "NSNotification", "-dealloc", note_dealloc },
    { "NSNotification", "-name", note_name },
    { "NSNotification", "-object", note_sender },
    { "NSNotification", "-userInfo", note_info },
    { "NSNotificationCenter", "-removeObserver:", center_remove },
    { "NSNotificationCenter", "-postNotificationName:object:userInfo:", center_post },
    { "NSNotificationCenter", "+defaultCenter", center_default },
    { "NSNotificationCenter", "-addObserver:selector:name:object:", center_add },
    { "NSNotificationCenter", "-addObserverForName:object:queue:usingBlock:", center_add_block },
    { "NSNotificationCenter", "-removeObserver:name:object:", center_remove },
    { "NSNotificationCenter", "-postNotificationName:object:", center_post },
    { "NSTimeZone", "+localTimeZone", tz_local },
    { "NSTimeZone", "+systemTimeZone", tz_local },
    { "NSTimeZone", "-secondsFromGMT", tz_seconds },
    { "NSTimeZone", "-name", tz_name },
    { "NSLocale", "+preferredLanguages", locale_preferredLanguages },
    { "NSLocale", "+currentLocale", locale_current },
    { "NSLocale", "+autoupdatingCurrentLocale", locale_current },
    { "NSFileManager", "+defaultManager", fm_default },
    { "NSFileManager", "-fileExistsAtPath:", fm_fileExists },
    { "NSFileManager", "-attributesOfItemAtPath:error:", fm_attributes },
    { "NSFileManager", "-createFileAtPath:contents:attributes:", fm_createFile },
    { "NSFileManager", "-attributesOfFileSystemForPath:error:", fm_volume },
    { "NSFileManager", "-removeItemAtPath:error:", fm_remove },
    { "NSFileManager", "-createDirectoryAtPath:withIntermediateDirectories:attributes:error:", fm_createDirectory },
    { "NSFileHandle", "+fileHandleForReadingAtPath:", fh_reading },
    { "NSFileHandle", "+fileHandleForUpdatingAtPath:", fh_updating },
    { "NSFileHandle", "+fileHandleForWritingAtPath:", fh_writing },
    { "NSFileHandle", "-closeFile", fh_close },
    { "NSFileHandle", "-readDataOfLength:", fh_read },
    { "NSFileHandle", "-readDataToEndOfFile", fh_readToEnd },
    { "NSFileHandle", "-seekToFileOffset:", fh_seek },
    { "NSFileHandle", "-offsetInFile", fh_offset },
    { "NSFileHandle", "-seekToEndOfFile", fh_seekEnd },
    { "NSFileHandle", "-writeData:", fh_write },
    { "NSString", "-lastPathComponent", s_lastPathComponent },
    { "NSString", "-stringByDeletingLastPathComponent", s_deleteLastPathComponent },
    { "NSString", "-pathExtension", s_pathExtension },
    { "NSBundle", "-pathForResource:ofType:", bundle_pathForResource },
    { "NSBundle", "-resourcePath", bundle_resourcePath },
    { "NSBundle", "-resourceURL", bundle_bundleURL }, { "NSBundle", "-bundleURL", bundle_bundleURL },
    { "NSBundle", "-appStoreReceiptURL", bundle_receiptURL },
    { "NSBundle", "-privateFrameworksURL", bundle_privateFrameworksURL },
    { "NSBundle", "-sharedFrameworksURL", bundle_sharedFrameworksURL },
    { "NSBundle", "-builtInPlugInsURL", bundle_plugInsURL }, { "NSBundle", "-executableURL", bundle_executableURL },
    { "NSBundle", "-URLForResource:withExtension:", bundle_urlForResource },
    { "NSTimer", "+scheduledTimerWithTimeInterval:target:selector:userInfo:repeats:", timer_scheduled },
    { "NSTimer", "+timerWithTimeInterval:target:selector:userInfo:repeats:", timer_scheduled },
    { "NSTimer", "-isValid", timer_is_valid },
    { "NSRunLoop", "-addTimer:forMode:", nop },
    { "NSTimer", "-invalidate", timer_invalidate },
    { "CADisplayLink", "+displayLinkWithTarget:selector:", link_create },
    { "CADisplayLink", "-setFrameInterval:", link_setFrameInterval },
    { "CADisplayLink", "-addToRunLoop:forMode:", nop }, { "CADisplayLink", "-removeFromRunLoop:forMode:", nop },
    { "CADisplayLink", "-setPreferredFramesPerSecond:", link_setPreferred }, { "CADisplayLink", "-setPaused:", link_setPaused },
    { "CADisplayLink", "-isPaused", link_paused }, { "CADisplayLink", "-timestamp", link_timestamp },
    { "CADisplayLink", "-duration", link_duration }, { "CADisplayLink", "-targetTimestamp", link_timestamp },
    { "CADisplayLink", "-invalidate", timer_invalidate },
    { "NSRunLoop", "+currentRunLoop", runloop_current },
    { "NSRunLoop", "+mainRunLoop", runloop_main },
    { "NSObject", "-performSelector:withObject:afterDelay:", perform_afterDelay },
};

void ios_uikit_init(void)
{
    (void)layer_class_eagl; (void)main_bundle_path; (void)bundle_app_name; (void)ret_self;
    ios_objc_add_methods(methods, sizeof methods / sizeof *methods);
    ios_objc_set_instance_size("UIDocumentPickerViewController", 2 * W_);
    ios_objc_set_instance_size("CGDataProvider", sizeof(struct cg_provider));
    ios_objc_set_instance_size("CGContext", sizeof(struct cg_bitmap));
    ios_objc_set_instance_size("CGImage", sizeof(struct cg_image));
    ios_objc_set_instance_size("CGColorSpace", 4);
    ios_objc_set_instance_size("CALayer", STATE_AT + sizeof(struct layer_state));
    ios_objc_set_instance_size("UIView", VIEW_SIZE);
    ios_objc_set_instance_size("UIViewController", STATE_AT + sizeof(struct vc_state));
    ios_objc_set_instance_size("NSURLConnection",sizeof(struct url_connection));
    ios_objc_set_instance_size("NSError",sizeof(struct url_error));
    ios_objc_set_instance_size("UIApplication", 16);
    ios_objc_set_instance_size("NSTimer", 16);
    ios_objc_set_instance_size("UISceneConfiguration", 8 * 8);
    ios_objc_set_instance_size("UIScene", 8 * 8);
    ios_objc_set_instance_size("UIWindowScene", 8 * 8);
    ios_objc_set_instance_size("UISceneSession", 8 * 8);
    ios_objc_set_instance_size("CADisplayLink", 16);
    ios_objc_set_instance_size("NSNotification",32);
    ios_objc_set_instance_size("EAGLContext", 16);
    ios_objc_set_instance_size("CMMotionManager", 12);
    ios_objc_set_instance_size("UITouch", STATE_AT + sizeof(struct touch_state));
    ios_objc_set_instance_size("UIEvent", STATE_AT + sizeof(struct event_state));
    ios_objc_set_instance_size("NSFileHandle", 8);
    static const char *const cg_names[] = {
        "_CGDataProviderCreateWithData", "_CGDataProviderRelease", "_CGColorSpaceCreateDeviceRGB",
        "_CGColorSpaceRelease", "_CGImageCreate", "_CGImageRelease", "_CGImageGetWidth", "_CGImageGetHeight", "_CGImageCreateWithJPEGDataProvider",
        "_CGBitmapContextCreate", "_CGContextDrawImage", "_CGContextRelease"
    };
    static const ios_host_fn_t cg_fns[] = {
        cg_provider_create, cg_release, cg_device_rgb, cg_release, cg_image_create, cg_release, cg_image_width, cg_image_height, cg_image_from_jpeg,
        cg_bitmap_create, cg_draw_image, cg_release
    };
    ios_host_add_functions(cg_names, cg_fns, sizeof cg_names / sizeof *cg_names);
    static const char *const sys_names[] = { "_SCNetworkReachabilityCreateWithAddress", "_SCNetworkReachabilityCreateWithName",
        "_SCNetworkReachabilityGetFlags", "_SCNetworkReachabilityScheduleWithRunLoop", "_SCNetworkReachabilityUnscheduleFromRunLoop",
        "_SCNetworkReachabilitySetCallback", "_SecItemCopyMatching", "_SecItemAdd", "_SecItemDelete",
        "_AudioSessionInitialize", "_AudioSessionSetActive", "_AudioSessionSetProperty", "_AudioSessionGetProperty",
        "_AudioSessionAddPropertyListener", "_AudioServicesPlaySystemSound", "_CC_MD5" };
    static const ios_host_fn_t sys_fns[] = { sys_reachability_create, sys_reachability_create, sys_reachability_flags,
        sys_true, sys_true, sys_true, sys_sec_not_found, sys_noerr, sys_noerr, sys_noerr, sys_noerr, sys_noerr,
        sys_audio_get_property, sys_noerr, sys_noerr, sys_cc_md5 };
    ios_host_add_functions(sys_names, sys_fns, sizeof sys_names / sizeof *sys_names);
    static const char *const names[] = { "_UIApplicationMain", "__NSGetExecutablePath" };
    static const ios_host_fn_t fns[] = { f_UIApplicationMain, dyld_executable_path };
    ios_host_add_functions(names, fns, sizeof names / sizeof *names);
}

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
 * the host agree on one object:
 *   +4 frame {x,y,w,h}  +20 superview  +24 layer  +28 scale  +32 subviews
 *   +36 hidden/flags    +40 tag
 */

#define _GNU_SOURCE
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/stat.h>
#include <math.h>

#include "ios_host.h"
#include "ios_objc.h"
#include "ios_foundation.h"
void ios_audio_init(void);
void ios_audio_pump(void);

extern uint32_t arm_exec_read32(uint32_t);
extern void arm_exec_write32(uint32_t, uint32_t);
extern void *arm_exec_a32_host_ptr(uint32_t);

static inline const char *gstr(uint32_t va) { return va ? (const char *)arm_exec_a32_host_ptr(va) : ""; }
static inline void *gp(uint32_t va) { return arm_exec_a32_host_ptr(va); }

#define SCREEN_W 288.0f
#define SCREEN_H 512.0f
#define SCREEN_SCALE 2.0f
#define VIEW_SIZE 64

static float fval(uint32_t bits) { float f; memcpy(&f, &bits, 4); return f; }
static uint32_t fbits(float f) { uint32_t u; memcpy(&u, &f, 4); return u; }
static void put_rect(uint32_t at, float x, float y, float w, float h)
{
    arm_exec_write32(at, fbits(x)); arm_exec_write32(at + 4, fbits(y));
    arm_exec_write32(at + 8, fbits(w)); arm_exec_write32(at + 12, fbits(h));
}
static void ret_float(uint32_t *r, float f) { r[0] = fbits(f); }

static void nop(uint32_t *r) { (void)r; }
static void ret_self(uint32_t *r) { (void)r; }
static void ret_zero(uint32_t *r) { r[0] = 0; }
static void ret_one(uint32_t *r) { r[0] = 1; }

/* ---- objects with host state -------------------------------------------------- */

static uint32_t singleton(uint32_t *slot, const char *cls)
{
    if (!*slot) *slot = ios_objc_new_object(ios_objc_class(cls), 0);
    return *slot;
}


/* ---- calls into the app run on the main guest thread --------------------------------------------------------------
 * Host code queues them; the main thread's runner executes them natively, so a callback that blocks lets every
 * other guest thread run. */
struct pending { uint32_t fn, a0, a1, a2, a3; };
static struct pending *calls;
static uint32_t call_head, call_tail, call_cap, call_desc;

static void defer_call(uint32_t fn, uint32_t a0, uint32_t a1, uint32_t a2, uint32_t a3)
{
    if (call_tail == call_cap) {
        if (call_head) { memmove(calls, calls + call_head, (call_tail - call_head) * sizeof *calls); call_tail -= call_head; call_head = 0; }
        if (call_tail == call_cap) { call_cap = call_cap ? call_cap * 2 : 64; calls = realloc(calls, call_cap * sizeof *calls); }
    }
    calls[call_tail++] = (struct pending){ fn, a0, a1, a2, a3 };
}
/* Send a message: a guest method is queued for the main thread, a host method runs now. */
static void defer_send_sel(uint32_t obj, uint32_t sel, uint32_t a, uint32_t b)
{
    uint32_t imp = ios_objc_imp(obj, sel);
    if (imp) defer_call(imp, obj, sel, a, b);
    else ios_objc_send_sel(obj, sel, a, b);
}
static void defer_send(uint32_t obj, const char *name, uint32_t a, uint32_t b)
{
    defer_send_sel(obj, ios_objc_sel(name), a, b);
}

/* ---- UIApplication --------------------------------------------------------------- */

static uint32_t the_app, the_delegate, the_window;
static int quit_requested;

static void app_shared(uint32_t *r) { r[0] = singleton(&the_app, "UIApplication"); }
static void app_setDelegate(uint32_t *r) { the_delegate = r[2]; }
static void app_delegate(uint32_t *r) { r[0] = the_delegate; }
static void app_keyWindow(uint32_t *r) { r[0] = the_window; }
static void app_orientation(uint32_t *r) { r[0] = 1; }   /* UIInterfaceOrientationPortrait */

/* ---- UIScreen, UIDevice, UILocale ---------------------------------------------------- */

static void screen_main(uint32_t *r)
{
    static uint32_t screen;
    r[0] = singleton(&screen, "UIScreen");
}
static void screen_bounds(uint32_t *r) { put_rect(r[12], 0, 0, SCREEN_W, SCREEN_H); }
static void screen_scale(uint32_t *r) { ret_float(r, SCREEN_SCALE); }
static void device_current(uint32_t *r)
{
    static uint32_t device;
    r[0] = singleton(&device, "UIDevice");
}
static void device_systemVersion(uint32_t *r) { r[0] = ns_string("10.3.3"); }
static void device_model(uint32_t *r) { r[0] = ns_string("iPhone"); }
static void device_idiom(uint32_t *r) { r[0] = 0; }      /* UIUserInterfaceIdiomPhone */
static void str_compare_options(uint32_t *r)           /* compare:options: numeric version compare */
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
    r[0] = (uint32_t)c;
}

/* ---- UIView / UIWindow / CALayer -------------------------------------------------------- */

static void view_alloc(uint32_t *r)
{
    r[0] = ios_objc_new_object(r[0], 0);
    arm_exec_write32(r[0] + 28, fbits(1.0f));
}
static void view_initWithFrame(uint32_t *r)         /* (self, _cmd, CGRect = 4 floats) */
{
    put_rect(r[0] + 4, fval(r[2]), fval(r[3]), fval(arm_exec_read32(r[13])), fval(arm_exec_read32(r[13] + 4)));
}
static void view_init(uint32_t *r) { put_rect(r[0] + 4, 0, 0, SCREEN_W, SCREEN_H); }
static void view_frame(uint32_t *r)
{
    for (int i = 0; i < 4; i++) arm_exec_write32(r[12] + 4 * i, arm_exec_read32(r[0] + 4 + 4 * i));
}
static void view_bounds(uint32_t *r)
{
    arm_exec_write32(r[12], 0);
    arm_exec_write32(r[12] + 4, 0);
    arm_exec_write32(r[12] + 8, arm_exec_read32(r[0] + 12));
    arm_exec_write32(r[12] + 12, arm_exec_read32(r[0] + 16));
}
static void view_setFrame(uint32_t *r)
{
    put_rect(r[0] + 4, fval(r[2]), fval(r[3]), fval(arm_exec_read32(r[13])), fval(arm_exec_read32(r[13] + 4)));
}
static void queue_tree(uint32_t view);
static int attached_to_window(uint32_t view);
static void view_addSubview(uint32_t *r)
{
    uint32_t subs = arm_exec_read32(r[0] + 32);
    if (!subs) {
        subs = ns_array();
        ios_objc_retain(subs);
        arm_exec_write32(r[0] + 32, subs);
    }
    ns_array_add(subs, r[2]);
    arm_exec_write32(r[2] + 20, r[0]);
    if (attached_to_window(r[0])) queue_tree(r[2]);
}
static void view_subviews(uint32_t *r)
{
    uint32_t subs = arm_exec_read32(r[0] + 32);
    r[0] = subs ? subs : ns_array();
}
static void view_superview(uint32_t *r) { r[0] = arm_exec_read32(r[0] + 20); }
static void view_removeFromSuperview(uint32_t *r) { arm_exec_write32(r[0] + 20, 0); }
static void view_layer(uint32_t *r)
{
    uint32_t layer = arm_exec_read32(r[0] + 24);
    if (!layer) {
        uint32_t cls = ios_objc_send(ios_objc_isa(r[0]), "layerClass", 0, 0, 0);
        fprintf(stderr, "[ui] layer of %s -> class %s\n", ios_objc_class_name(ios_objc_isa(r[0])), cls ? ios_objc_class_name(cls) : "(none)");
        layer = ios_objc_new_object(cls ? cls : ios_objc_class("CALayer"), 0);
        arm_exec_write32(r[0] + 24, layer);
    }
    r[0] = layer;
}
static void view_layerClass(uint32_t *r) { r[0] = ios_objc_class("CALayer"); }
static void view_scale(uint32_t *r) { r[0] = arm_exec_read32(r[0] + 28); }
static void view_setScale(uint32_t *r) { arm_exec_write32(r[0] + 28, r[2]); }
static uint32_t the_root;
static void window_makeKey(uint32_t *r);
static void layer_class_eagl(uint32_t *r) { r[0] = ios_objc_class("CAEAGLLayer"); }


/* ---- layout: a view added to a visible window is laid out before the next frame ------------------------------- */
static uint32_t *layout_queue;
static uint32_t layout_count, layout_cap;
static void queue_layout(uint32_t view)
{
    if (!view) return;
    for (uint32_t i = 0; i < layout_count; i++) if (layout_queue[i] == view) return;
    if (layout_count == layout_cap) {
        layout_cap = layout_cap ? layout_cap * 2 : 16;
        layout_queue = realloc(layout_queue, layout_cap * sizeof *layout_queue);
    }
    layout_queue[layout_count++] = ios_objc_retain(view);
}
static int attached_to_window(uint32_t view)
{
    for (int depth = 0; view && depth < 64; depth++) {
        if (view == the_window) return 1;
        view = arm_exec_read32(view + 20);
    }
    return 0;
}
static void queue_tree(uint32_t view)
{
    queue_layout(view);
    uint32_t subs = arm_exec_read32(view + 32);
    for (uint32_t i = 0, n = subs ? ns_array_count(subs) : 0; i < n; i++) queue_tree(ns_array_at(subs, i));
}
static void run_layout(void)
{
    while (layout_count) {
        uint32_t view = layout_queue[0];
        memmove(layout_queue, layout_queue + 1, --layout_count * sizeof *layout_queue);
        if (attached_to_window(view)) defer_send(view, "layoutSubviews", 0, 0);
        ios_objc_release(NULL, view);
    }
}
static void view_setNeedsLayout(uint32_t *r) { queue_layout(r[0]); }
static void view_layoutIfNeeded(uint32_t *r) { (void)r; run_layout(); }
static void vc_attach(uint32_t vc)
{
    uint32_t view = ios_objc_send(vc, "view", 0, 0, 0);
    if (!view && ios_objc_responds(ios_objc_isa(vc), ios_objc_sel("loadView"))) {
        ios_objc_send(vc, "loadView", 0, 0, 0);
        view = ios_objc_send(vc, "view", 0, 0, 0);
    }
    if (ios_objc_responds(ios_objc_isa(vc), ios_objc_sel("viewDidLoad"))) ios_objc_send(vc, "viewDidLoad", 0, 0, 0);
    if (!view) return;
    uint32_t args[4] = { the_window, 0, view };
    view_addSubview(args);
    put_rect(view + 4, 0, 0, SCREEN_W, SCREEN_H);
    queue_tree(view);
    if (ios_objc_responds(ios_objc_isa(vc), ios_objc_sel("viewWillAppear:"))) ios_objc_send(vc, "viewWillAppear:", 0, 0, 0);
    if (ios_objc_responds(ios_objc_isa(vc), ios_objc_sel("viewDidAppear:"))) ios_objc_send(vc, "viewDidAppear:", 0, 0, 0);
}
static void window_setRoot(uint32_t *r) { the_root = r[2]; if (the_window) vc_attach(r[2]); }

static void window_makeKey(uint32_t *r)
{
    the_window = r[0];
    queue_tree(r[0]);
    if (the_root) vc_attach(the_root);
}

/* ---- UIViewController ---------------------------------------------------------------------- */

static void vc_setView(uint32_t *r) { arm_exec_write32(r[0] + 4, r[2]); }
static void vc_view(uint32_t *r) { r[0] = arm_exec_read32(r[0] + 4); }

/* ---- UIColor ---------------------------------------------------------------------------------- */

static void color_any(uint32_t *r)
{
    static uint32_t color, image;
    r[0] = ios_objc_is_kind_of(r[0], "UIImage") || r[0] == ios_objc_class("UIImage") ? singleton(&image, "UIImage") : singleton(&color, "UIColor");
}

/* ---- NSBundle ------------------------------------------------------------------------------------ */

static uint32_t main_bundle_path(void)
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
void ios_uikit_set_app_name(const char *name) { snprintf(app_dir_name, sizeof app_dir_name, "%s", name); }

static void bundle_main(uint32_t *r)
{
    static uint32_t bundle;
    r[0] = singleton(&bundle, "NSBundle");
}
static void bundle_path(uint32_t *r)
{
    char path[1200];
    snprintf(path, sizeof path, "%s/%s", ios_host_bundle_virtual(), app_dir_name);
    r[0] = ns_string(path);
}
static void bundle_infoDictionary(uint32_t *r)
{
    static uint32_t info;
    if (!info) { info = ns_dict(); ios_objc_retain(info); }
    r[0] = info;
}
static void bundle_localizedString(uint32_t *r)         /* (key, value, table): fall back to value or key */
{
    r[0] = r[3] ? r[3] : r[2];
}

/* ---- NSUserDefaults ----------------------------------------------------------------------------------- */

static uint32_t defaults_dict(void)
{
    static uint32_t dict;
    if (!dict) { dict = ns_dict(); ios_objc_retain(dict); }
    return dict;
}
static void defaults_standard(uint32_t *r)
{
    static uint32_t d;
    r[0] = singleton(&d, "NSUserDefaults");
}
static void defaults_objectForKey(uint32_t *r) { r[0] = ns_dict_get(defaults_dict(), r[2]); }
static void defaults_setObject(uint32_t *r) { ns_dict_set(defaults_dict(), r[3], r[2]); }
static void defaults_remove(uint32_t *r) { (void)r; }
static void defaults_integerForKey(uint32_t *r) { r[0] = ios_objc_send(ns_dict_get(defaults_dict(), r[2]), "intValue", 0, 0, 0); }


static void tz_local(uint32_t *r) { static uint32_t z; r[0] = singleton(&z, "NSTimeZone"); }
static void tz_seconds(uint32_t *r)
{
    time_t t = time(NULL);
    struct tm tm;
    localtime_r(&t, &tm);
    r[0] = (uint32_t)tm.tm_gmtoff;
}
static void tz_name(uint32_t *r) { r[0] = ns_string("UTC"); }

/* ---- NSNotificationCenter, NSLocale, NSFileManager, NSThread ---------------------------------------------- */

static void center_default(uint32_t *r)
{
    static uint32_t c;
    r[0] = singleton(&c, "NSNotificationCenter");
}
static void locale_preferredLanguages_empty(uint32_t *r) { r[0] = ns_array(); }
static void locale_preferredLanguages(uint32_t *r)
{
    uint32_t a = ns_array();
    ns_array_add(a, ns_string("en"));
    r[0] = a;
}
static void locale_current(uint32_t *r)
{
    static uint32_t l;
    r[0] = singleton(&l, "NSLocale");
}
static void fm_default(uint32_t *r)
{
    static uint32_t f;
    r[0] = singleton(&f, "NSFileManager");
}
static void fm_fileExists(uint32_t *r)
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

static uint32_t handle_open(uint32_t cls, uint32_t path, const char *mode)
{
    char *p = ns_utf8(path), host[2048];
    FILE *f = fopen(ios_host_path(p, host, sizeof host), mode);
    if (!f) fprintf(stderr, "[ios] open failed: %s (%s)\n", p, host);
    free(p);
    if (!f) return 0;
    for (uint32_t i = 1; i < MAX_HANDLES; i++)
        if (!handles[i]) {
            handles[i] = f;
            uint32_t obj = ios_objc_new_object(cls, 0);
            arm_exec_write32(obj + 4, i);
            return ios_objc_autorelease(obj);
        }
    fclose(f);
    return 0;
}
static FILE *handle_of(uint32_t obj)
{
    uint32_t i = obj ? arm_exec_read32(obj + 4) : 0;
    return i < MAX_HANDLES ? handles[i] : NULL;
}
static void fh_reading(uint32_t *r) { r[0] = handle_open(r[0], r[2], "rb"); }
static void fh_updating(uint32_t *r) { r[0] = handle_open(r[0], r[2], "r+b"); }
static void fh_writing(uint32_t *r) { r[0] = handle_open(r[0], r[2], "r+b"); }
static void fh_close(uint32_t *r)
{
    uint32_t i = arm_exec_read32(r[0] + 4);
    if (i < MAX_HANDLES && handles[i]) { fclose(handles[i]); handles[i] = NULL; }
}
static void fh_read(uint32_t *r)                 /* readDataOfLength: */
{
    FILE *f = handle_of(r[0]);
    uint8_t *buf = malloc(r[2] ? r[2] : 1);
    size_t n = f ? fread(buf, 1, r[2], f) : 0;
    r[0] = ns_data(buf, (uint32_t)n);
    free(buf);
}
static void fh_readToEnd(uint32_t *r)
{
    FILE *f = handle_of(r[0]);
    long here = f ? ftell(f) : 0, end = 0;
    if (f) { fseek(f, 0, SEEK_END); end = ftell(f); fseek(f, here, SEEK_SET); }
    uint32_t a[3] = { r[0], 0, (uint32_t)(end - here) };
    fh_read(a);
    r[0] = a[0];
}
static void fh_seek(uint32_t *r)                 /* seekToFileOffset: (unsigned long long in r2:r3) */
{
    FILE *f = handle_of(r[0]);
    if (f) fseek(f, (long)r[2], SEEK_SET);
}
static void fh_offset(uint32_t *r)
{
    FILE *f = handle_of(r[0]);
    long v = f ? ftell(f) : 0;
    r[0] = (uint32_t)v;
    r[1] = 0;
}
static void fh_seekEnd(uint32_t *r)
{
    FILE *f = handle_of(r[0]);
    long v = 0;
    if (f) { fseek(f, 0, SEEK_END); v = ftell(f); }
    r[0] = (uint32_t)v;
    r[1] = 0;
}
static void fh_write(uint32_t *r)
{
    FILE *f = handle_of(r[0]);
    uint32_t n;
    const uint8_t *p = ns_data_bytes(r[2], &n);
    if (f && p) fwrite(p, 1, n, f);
}
static void fm_createFile(uint32_t *r)           /* createFileAtPath:contents:attributes: */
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
static void fm_createDirectory(uint32_t *r)      /* createDirectoryAtPath:withIntermediateDirectories:attributes:error: */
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
static void s_lastPathComponent(uint32_t *r)
{
    char *a = ns_utf8(r[0]);
    const char *s = strrchr(a, '/');
    r[0] = ns_string(s ? s + 1 : a);
    free(a);
}
static void s_deleteLastPathComponent(uint32_t *r)
{
    char *a = ns_utf8(r[0]);
    char *s = strrchr(a, '/');
    if (s) *(s == a ? s + 1 : s) = 0;
    r[0] = ns_string(a);
    free(a);
}
static void s_pathExtension(uint32_t *r)
{
    char *a = ns_utf8(r[0]);
    const char *s = strrchr(a, '.'), *slash = strrchr(a, '/');
    r[0] = ns_string(s && (!slash || s > slash) ? s + 1 : "");
    free(a);
}
static void bundle_pathForResource(uint32_t *r)  /* pathForResource:ofType: */
{
    char *name = ns_utf8(r[2]), *type = r[3] ? ns_utf8(r[3]) : strdup(""), path[2048], host[2048];
    snprintf(path, sizeof path, "%s/%s/%s%s%s", ios_host_bundle_virtual(), app_dir_name, name, *type ? "." : "", type);
    struct stat st;
    r[0] = !stat(ios_host_path(path, host, sizeof host), &st) ? ns_string(path) : 0;
    free(name); free(type);
}
static void bundle_resourcePath(uint32_t *r) { bundle_path(r); }

/* ---- timers, display links, delayed performs: the run loop -------------------------------------------------- */

struct timer {
    uint32_t object, target, sel, info, arg;
    double next, interval;
    int kind, repeats, active, frames;
};
enum { T_TIMER, T_LINK, T_PERFORM };
static struct timer *timers;
static uint32_t timer_count, timer_cap;

static double now(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (double)t.tv_sec + t.tv_nsec / 1e9;
}

static uint32_t timer_add(const struct timer *t, const char *cls)
{
    if (timer_count == timer_cap) {
        timer_cap = timer_cap ? timer_cap * 2 : 64;
        timers = realloc(timers, timer_cap * sizeof *timers);
    }
    uint32_t id = timer_count++;
    timers[id] = *t;
    timers[id].active = 1;
    uint32_t obj = cls ? ios_objc_new_object(ios_objc_class(cls), 0) : 0;
    if (obj) arm_exec_write32(obj + 4, id + 1);
    timers[id].object = obj;
    return obj;
}
static double dbl_arg(const uint32_t *r, int i)
{
    uint64_t bits = (uint64_t)r[i + 1] << 32 | r[i];
    double d;
    memcpy(&d, &bits, 8);
    return d;
}
/* +scheduledTimerWithTimeInterval:target:selector:userInfo:repeats: (double in r2:r3) */
static void timer_scheduled(uint32_t *r)
{
    double interval = dbl_arg(r, 2);
    struct timer t = { .target = r[13] ? arm_exec_read32(r[13]) : 0, .sel = arm_exec_read32(r[13] + 4),
                       .info = arm_exec_read32(r[13] + 8), .repeats = (int)arm_exec_read32(r[13] + 12),
                       .interval = interval, .next = now() + interval, .kind = T_TIMER };
    r[0] = ios_objc_autorelease(timer_add(&t, "NSTimer"));
}
static void timer_invalidate(uint32_t *r)
{
    uint32_t id = arm_exec_read32(r[0] + 4);
    if (id && id <= timer_count) timers[id - 1].active = 0;
}
static void link_create(uint32_t *r)                  /* +displayLinkWithTarget:selector: */
{
    struct timer t = { .target = r[2], .sel = r[3], .interval = 1.0 / 60, .frames = 1, .kind = T_LINK, .repeats = 1 };
    t.next = now() + t.interval;
    r[0] = ios_objc_autorelease(timer_add(&t, "CADisplayLink"));
}
static void link_setFrameInterval(uint32_t *r)
{
    uint32_t id = arm_exec_read32(r[0] + 4);
    if (id && id <= timer_count) {
        timers[id - 1].frames = r[2] ? (int)r[2] : 1;
        timers[id - 1].interval = timers[id - 1].frames / 60.0;
    }
}
/* -performSelector:withObject:afterDelay: (double in r4:r5 after the three words) */
static void perform_afterDelay(uint32_t *r)
{
    double delay = dbl_arg(r, 4 > 3 ? 4 : 4);
    (void)delay;
    uint64_t bits = (uint64_t)arm_exec_read32(r[13] + 4) << 32 | arm_exec_read32(r[13]);
    double d;
    memcpy(&d, &bits, 8);
    struct timer t = { .target = r[0], .sel = r[2], .arg = r[3], .next = now() + d, .kind = T_PERFORM };
    timer_add(&t, NULL);
}
static void runloop_current(uint32_t *r)
{
    static uint32_t rl;
    r[0] = singleton(&rl, "NSRunLoop");
}

/* Run due timers; returns the time until the next one. */
static double fire_due(void)
{
    double t = now(), wait = 0.016;
    for (uint32_t i = 0; i < timer_count; i++) {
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
extern uint32_t ios_gles1_drawable_storage(uint32_t target, int width, int height);
extern void ios_gles1_present_blit(uint32_t host_fbo, int w, int h);
static uint32_t win_host_fbo;
static int egl_ready;

static void eagl_alloc(uint32_t *r) { r[0] = ios_objc_new_object(r[0], 0); }
static void eagl_initWithAPI(uint32_t *r)
{
    if (!egl_ready) egl_ready = arm_exec_host_egl_init();
    if (!egl_ready) fprintf(stderr, "[ios] no host GL context\n");
    arm_exec_write32(r[0] + 4, r[2]);
}
static uint32_t current_context;
static void eagl_setCurrent(uint32_t *r)
{
    current_context = r[2];
    if (r[2] && !egl_ready) egl_ready = arm_exec_host_egl_init();
    r[0] = 1;
}
static void eagl_current(uint32_t *r) { r[0] = current_context; }
static void eagl_renderbufferStorage(uint32_t *r)
{
    int w, h;
    arm_exec_host_fb_size(&w, &h);
    win_host_fbo = ios_gles1_drawable_storage(r[2], w, h);
    r[0] = win_host_fbo != 0;
}
extern int ios_gles1_snapshot(const char *path, int w, int h, uint32_t host_fbo);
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
static void eagl_present(uint32_t *r)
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


/* ---- system services with no device behind them: reachability, keychain, audio session ------------------- */

static void sys_reachability_create(uint32_t *r)
{
    static uint32_t ref;
    if (!ref) ref = ios_objc_new_object(ios_objc_class("NSObject"), 0);
    r[0] = ref;
}
static void sys_reachability_flags(uint32_t *r)      /* (ref, flags*): offline */
{
    arm_exec_write32(r[1], 0);
    r[0] = 1;
}
static void sys_true(uint32_t *r) { r[0] = 1; }
static void sys_noerr(uint32_t *r) { r[0] = 0; }
static void sys_sec_not_found(uint32_t *r) { r[0] = (uint32_t)-25300; }
static void sys_audio_get_property(uint32_t *r)      /* AudioSessionGetProperty(id, size*, data*) */
{
    if (r[1] && r[2]) {
        uint32_t n = arm_exec_read32(r[1]);
        for (uint32_t i = 0; i < n; i += 4) arm_exec_write32(r[2] + i, 0);
    }
    r[0] = 0;
}
static void sys_cc_md5(uint32_t *r)                  /* (data, len, md) */
{
    static const uint32_t K[64] = {
        0xd76aa478,0xe8c7b756,0x242070db,0xc1bdceee,0xf57c0faf,0x4787c62a,0xa8304613,0xfd469501,0x698098d8,0x8b44f7af,
        0xffff5bb1,0x895cd7be,0x6b901122,0xfd987193,0xa679438e,0x49b40821,0xf61e2562,0xc040b340,0x265e5a51,0xe9b6c7aa,
        0xd62f105d,0x02441453,0xd8a1e681,0xe7d3fbc8,0x21e1cde6,0xc33707d6,0xf4d50d87,0x455a14ed,0xa9e3e905,0xfcefa3f8,
        0x676f02d9,0x8d2a4c8a,0xfffa3942,0x8771f681,0x6d9d6122,0xfde5380c,0xa4beea44,0x4bdecfa9,0xf6bb4b60,0xbebfbc70,
        0x289b7ec6,0xeaa127fa,0xd4ef3085,0x04881d05,0xd9d4d039,0xe6db99e5,0x1fa27cf8,0xc4ac5665,0xf4292244,0x432aff97,
        0xab9423a7,0xfc93a039,0x655b59c3,0x8f0ccc92,0xffeff47d,0x85845dd1,0x6fa87e4f,0xfe2ce6e0,0xa3014314,0x4e0811a1,
        0xf7537e82,0xbd3af235,0x2ad7d2bb,0xeb86d391 };
    static const uint8_t S[64] = { 7,12,17,22,7,12,17,22,7,12,17,22,7,12,17,22, 5,9,14,20,5,9,14,20,5,9,14,20,5,9,14,20,
                                   4,11,16,23,4,11,16,23,4,11,16,23,4,11,16,23, 6,10,15,21,6,10,15,21,6,10,15,21,6,10,15,21 };
    uint32_t len = r[1], out = r[2], ret = out;
    const uint8_t *in = gp(r[0]);
    size_t total = ((size_t)len + 8) / 64 * 64 + 64;
    uint8_t *m = calloc(total, 1);
    memcpy(m, in, len);
    m[len] = 0x80;
    uint64_t bits = (uint64_t)len * 8;
    memcpy(m + total - 8, &bits, 8);
    uint32_t a0 = 0x67452301, b0 = 0xefcdab89, c0 = 0x98badcfe, d0 = 0x10325476;
    for (size_t off = 0; off < total; off += 64) {
        uint32_t w[16], a = a0, b = b0, c = c0, d = d0;
        memcpy(w, m + off, 64);
        for (int i = 0; i < 64; i++) {
            uint32_t f, g;
            if (i < 16) { f = (b & c) | (~b & d); g = (uint32_t)i; }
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
extern void arm_exec_host_fb_size(int *w, int *h);

/* UITouch fields: +4 x, +8 y, +12 prev x, +16 prev y, +20 phase, +24 tapCount, +28 view, +32 timestamp (double) */
static uint32_t the_touch, the_event, last_tap_ms_x, tap_count;
static double last_down_time;
static float last_down_x, last_down_y;

static void touch_location(uint32_t *r)             /* locationInView: -> CGPoint via r12 */
{
    arm_exec_write32(r[12], arm_exec_read32(r[0] + 4));
    arm_exec_write32(r[12] + 4, arm_exec_read32(r[0] + 8));
}
static void touch_previous(uint32_t *r)
{
    arm_exec_write32(r[12], arm_exec_read32(r[0] + 12));
    arm_exec_write32(r[12] + 4, arm_exec_read32(r[0] + 16));
}
static void touch_phase(uint32_t *r) { r[0] = arm_exec_read32(r[0] + 20); }
static void touch_tapCount(uint32_t *r) { r[0] = arm_exec_read32(r[0] + 24); }
static void touch_view(uint32_t *r) { r[0] = arm_exec_read32(r[0] + 28); }
static void touch_timestamp(uint32_t *r)
{
    r[1] = arm_exec_read32(r[0] + 36);
    r[0] = arm_exec_read32(r[0] + 32);
}
static void event_allTouches(uint32_t *r) { r[0] = arm_exec_read32(r[0] + 4); }

static uint32_t find_touch_view(uint32_t view, uint32_t sel)
{
    uint32_t subs = arm_exec_read32(view + 32);
    for (uint32_t n = subs ? ns_array_count(subs) : 0; n; n--) {        /* topmost first */
        uint32_t found = find_touch_view(ns_array_at(subs, n - 1), sel);
        if (found) return found;
    }
    return ios_objc_imp(view, sel) ? view : 0;
}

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
    int action;
    float x, y;
    int fw = 0, fh = 0;
    while (arm_exec_touch_poll(&action, &x, &y) || scripted_pointer(&action, &x, &y)) {
        if (!the_window) continue;
        arm_exec_host_fb_size(&fw, &fh);
        float px = fw ? x * SCREEN_W / (float)fw : x, py = fh ? y * SCREEN_H / (float)fh : y;
        if (!the_touch) {
            the_touch = ios_objc_new_object(ios_objc_class("UITouch"), 0);
            the_event = ios_objc_new_object(ios_objc_class("UIEvent"), 0);
            uint32_t set = ns_set();
            ios_objc_retain(set);
            ns_set_add(set, the_touch);
            arm_exec_write32(the_event + 4, set);
        }
        const char *name;
        uint32_t phase;
        double now_s = now();
        if (action == 0) {
            name = "touchesBegan:withEvent:"; phase = 0;
            tap_count = (now_s - last_down_time < 0.3 && fabsf(px - last_down_x) < 20 && fabsf(py - last_down_y) < 20) ? tap_count + 1 : 1;
            last_down_time = now_s; last_down_x = px; last_down_y = py;
            arm_exec_write32(the_touch + 12, fbits(px)); arm_exec_write32(the_touch + 16, fbits(py));
        } else if (action == 2) {
            name = "touchesMoved:withEvent:"; phase = 1;
            arm_exec_write32(the_touch + 12, arm_exec_read32(the_touch + 4));
            arm_exec_write32(the_touch + 16, arm_exec_read32(the_touch + 8));
        } else {
            name = action == 1 ? "touchesEnded:withEvent:" : "touchesCancelled:withEvent:"; phase = action == 1 ? 3 : 4;
            arm_exec_write32(the_touch + 12, arm_exec_read32(the_touch + 4));
            arm_exec_write32(the_touch + 16, arm_exec_read32(the_touch + 8));
        }
        arm_exec_write32(the_touch + 4, fbits(px));
        arm_exec_write32(the_touch + 8, fbits(py));
        arm_exec_write32(the_touch + 20, phase);
        arm_exec_write32(the_touch + 24, tap_count);
        uint64_t bits;
        memcpy(&bits, &now_s, 8);
        arm_exec_write32(the_touch + 32, (uint32_t)bits);
        arm_exec_write32(the_touch + 36, (uint32_t)(bits >> 32));
        uint32_t sel = ios_objc_sel(name);
        uint32_t view = find_touch_view(the_window, sel);
        arm_exec_write32(the_touch + 28, view);
        if (view) defer_send_sel(view, sel, arm_exec_read32(the_event + 4), the_event);
    }
}

/* The main thread's runner: pops queued calls, otherwise runs timers and layout and yields. */
extern void arm_exec_a32_image_yield(void);
static double quit_at;
static void ui_next(uint32_t *r)
{
    if (!call_desc) call_desc = ios_host_data_alloc(48);
    for (;;) {
        if (call_head < call_tail) {
            struct pending *c = &calls[call_head++];
            uint32_t *d = (uint32_t *)arm_exec_a32_host_ptr(call_desc);
            d[0] = c->fn; d[1] = c->a0; d[2] = c->a1; d[3] = c->a2; d[4] = c->a3; d[5] = d[6] = 0;
            r[0] = call_desc;
            return;
        }
        call_head = call_tail = 0;
        if (quit_requested || ios_objc_failed() || ios_host_stopped() || (quit_at && now() >= quit_at)) {
            ios_host_jump(0xffffffffu);                 /* the process ends */
            r[0] = 0;
            return;
        }
        dispatch_pointers();
        run_layout();
        double wait = fire_due();
        ios_audio_pump();
        if (call_head < call_tail) continue;
        if (wait > 0.002) usleep(200);
        arm_exec_a32_image_yield();
        r[0] = 0;
        return;
    }
}

static void f_UIApplicationMain(uint32_t *r)         /* (argc, argv, principalClassName, delegateClassName) */
{
    uint32_t app = singleton(&the_app, "UIApplication");
    char *dname = r[3] ? ns_utf8(r[3]) : NULL;
    uint32_t dcls = dname ? ios_objc_class(dname) : 0;
    if (dcls) {
        the_delegate = ios_objc_send(ios_objc_send(dcls, "alloc", 0, 0, 0), "init", 0, 0, 0);
        fprintf(stderr, "[ios] app delegate %s=%#x\n", dname, the_delegate);
    } else fprintf(stderr, "[ios] no app delegate class '%s'\n", dname ? dname : "(nil)");
    free(dname);
    if (the_delegate) {
        uint32_t cls = ios_objc_isa(the_delegate);
        if (ios_objc_responds(cls, ios_objc_sel("application:didFinishLaunchingWithOptions:")))
            defer_send(the_delegate, "application:didFinishLaunchingWithOptions:", app, ns_dict());
        else if (ios_objc_responds(cls, ios_objc_sel("applicationDidFinishLaunching:")))
            defer_send(the_delegate, "applicationDidFinishLaunching:", app, 0);
        if (ios_objc_responds(cls, ios_objc_sel("applicationDidBecomeActive:")))
            defer_send(the_delegate, "applicationDidBecomeActive:", app, 0);
    }
    const char *limit = getenv("LUNARIA_IOS_SECONDS");
    quit_at = limit ? now() + atof(limit) : 0;
    ios_audio_init();
    /* The rest of the process is the runner: never returns here. */
    ios_host_jump(ios_host_runner_code(ui_next));
}

/* ---- tables -------------------------------------------------------------------------------------------------------- */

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
    { "UIApplication", "+sharedApplication", app_shared },
    { "UIApplication", "-setDelegate:", app_setDelegate },
    { "UIApplication", "-delegate", app_delegate },
    { "UIApplication", "-keyWindow", app_keyWindow },
    { "UIApplication", "-statusBarOrientation", app_orientation },
    { "UIApplication", "-setStatusBarHidden:", nop },
    { "UIApplication", "-setIdleTimerDisabled:", nop },
    { "UIApplication", "-setStatusBarOrientation:", nop },
    { "UIApplication", "-registerForRemoteNotificationTypes:", nop },
    { "UIApplication", "-openURL:", ret_zero },
    { "UIScreen", "+mainScreen", screen_main },
    { "UIScreen", "-bounds", screen_bounds },
    { "UIScreen", "-applicationFrame", screen_bounds },
    { "UIScreen", "-scale", screen_scale },
    { "UIDevice", "+currentDevice", device_current },
    { "UIDevice", "-systemVersion", device_systemVersion },
    { "UIDevice", "-model", device_model },
    { "UIDevice", "-userInterfaceIdiom", device_idiom },
    { "UIDevice", "-beginGeneratingDeviceOrientationNotifications", nop },
    { "NSString", "-compare:options:", str_compare_options },

    { "UIView", "+alloc", view_alloc },
    { "UIView", "+layerClass", view_layerClass },
    { "UIView", "-init", view_init },
    { "UIView", "-initWithFrame:", view_initWithFrame },
    { "UIView", "-frame", view_frame },
    { "UIView", "-bounds", view_bounds },
    { "UIView", "-setFrame:", view_setFrame },
    { "UIView", "-addSubview:", view_addSubview },
    { "UIView", "-subviews", view_subviews },
    { "UIView", "-superview", view_superview },
    { "UIView", "-removeFromSuperview", view_removeFromSuperview },
    { "UIView", "-layer", view_layer },
    { "UIView", "-contentScaleFactor", view_scale },
    { "UIView", "-setContentScaleFactor:", view_setScale },
    { "UIView", "-setOpaque:", nop },
    { "UIView", "-setHidden:", nop },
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
    { "UIView", "-setUserInteractionEnabled:", nop },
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
    { "UIWindow", "-setRootViewController:", window_setRoot },
    { "UIViewController", "-viewDidLoad", nop },
    { "UIViewController", "-viewWillAppear:", nop },
    { "UIViewController", "-viewDidAppear:", nop },
    { "UIViewController", "-viewWillDisappear:", nop },
    { "UIViewController", "-viewDidDisappear:", nop },
    { "UIViewController", "-didReceiveMemoryWarning", nop },
    { "UIViewController", "-presentViewController:animated:completion:", nop },
    { "UIViewController", "-dismissViewControllerAnimated:completion:", nop },
    { "UIViewController", "-presentModalViewController:animated:", nop },
    { "UIViewController", "-dismissModalViewControllerAnimated:", nop },
    { "UIViewController", "-setNeedsUpdateOfScreenEdgesDeferringSystemGestures", nop },
    { "UIViewController", "-setView:", vc_setView },
    { "UIViewController", "-view", vc_view },
    { "UIViewController", "-initWithNibName:bundle:", ret_self },
    { "CALayer", "-setOpaque:", nop },
    { "CAEAGLLayer", "-setDrawableProperties:", nop },
    { "UIColor", "+whiteColor", color_any },
    { "UIColor", "+blackColor", color_any },
    { "UIColor", "+clearColor", color_any },

    { "NSBundle", "+mainBundle", bundle_main },
    { "NSBundle", "-bundlePath", bundle_path },
    { "NSBundle", "-infoDictionary", bundle_infoDictionary },
    { "NSBundle", "-objectForInfoDictionaryKey:", ret_zero },
    { "NSBundle", "-localizedStringForKey:value:table:", bundle_localizedString },
    { "NSUserDefaults", "+standardUserDefaults", defaults_standard },
    { "NSUserDefaults", "-objectForKey:", defaults_objectForKey },
    { "NSUserDefaults", "-integerForKey:", defaults_integerForKey },
    { "NSUserDefaults", "-setObject:forKey:", defaults_setObject },
    { "NSUserDefaults", "-removeObjectForKey:", defaults_remove },
    { "NSUserDefaults", "-synchronize", ret_one },
    { "NSNotificationCenter", "+defaultCenter", center_default },
    { "NSNotificationCenter", "-addObserver:selector:name:object:", nop },
    { "NSNotificationCenter", "-removeObserver:name:object:", nop },
    { "NSNotificationCenter", "-postNotificationName:object:", nop },
    { "NSTimeZone", "+localTimeZone", tz_local },
    { "NSTimeZone", "+systemTimeZone", tz_local },
    { "NSTimeZone", "-secondsFromGMT", tz_seconds },
    { "NSTimeZone", "-name", tz_name },
    { "NSLocale", "+preferredLanguages", locale_preferredLanguages },
    { "NSLocale", "+autoupdatingCurrentLocale", locale_current },
    { "NSFileManager", "+defaultManager", fm_default },
    { "NSFileManager", "-fileExistsAtPath:", fm_fileExists },
    { "NSFileManager", "-createFileAtPath:contents:attributes:", fm_createFile },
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
    { "NSTimer", "+scheduledTimerWithTimeInterval:target:selector:userInfo:repeats:", timer_scheduled },
    { "NSTimer", "-invalidate", timer_invalidate },
    { "CADisplayLink", "+displayLinkWithTarget:selector:", link_create },
    { "CADisplayLink", "-setFrameInterval:", link_setFrameInterval },
    { "CADisplayLink", "-addToRunLoop:forMode:", nop },
    { "CADisplayLink", "-invalidate", timer_invalidate },
    { "NSRunLoop", "+currentRunLoop", runloop_current },
    { "NSRunLoop", "+mainRunLoop", runloop_current },
    { "NSObject", "-performSelector:withObject:afterDelay:", perform_afterDelay },
};

void ios_uikit_init(void)
{
    (void)layer_class_eagl; (void)main_bundle_path; (void)bundle_app_name; (void)ret_self;
    ios_objc_add_methods(methods, sizeof methods / sizeof *methods);
    ios_objc_set_instance_size("UIView", VIEW_SIZE);
    ios_objc_set_instance_size("UIViewController", 16);
    ios_objc_set_instance_size("UIApplication", 16);
    ios_objc_set_instance_size("EAGLContext", 16);
    ios_objc_set_instance_size("UITouch", 48);
    ios_objc_set_instance_size("UIEvent", 16);
    ios_objc_set_instance_size("NSFileHandle", 8);
    static const char *const sys_names[] = { "_SCNetworkReachabilityCreateWithAddress", "_SCNetworkReachabilityCreateWithName",
        "_SCNetworkReachabilityGetFlags", "_SCNetworkReachabilityScheduleWithRunLoop", "_SCNetworkReachabilityUnscheduleFromRunLoop",
        "_SCNetworkReachabilitySetCallback", "_SecItemCopyMatching", "_SecItemAdd", "_SecItemDelete",
        "_AudioSessionInitialize", "_AudioSessionSetActive", "_AudioSessionSetProperty", "_AudioSessionGetProperty",
        "_AudioSessionAddPropertyListener", "_AudioServicesPlaySystemSound", "_CC_MD5" };
    static const ios_host_fn_t sys_fns[] = { sys_reachability_create, sys_reachability_create, sys_reachability_flags,
        sys_true, sys_true, sys_true, sys_sec_not_found, sys_noerr, sys_noerr, sys_noerr, sys_noerr, sys_noerr,
        sys_audio_get_property, sys_noerr, sys_noerr, sys_cc_md5 };
    ios_host_add_functions(sys_names, sys_fns, sizeof sys_names / sizeof *sys_names);
    static const char *const names[] = { "_UIApplicationMain" };
    static const ios_host_fn_t fns[] = { f_UIApplicationMain };
    ios_host_add_functions(names, fns, sizeof names / sizeof *names);
}

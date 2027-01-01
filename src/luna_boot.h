/*
 * Copyright © 2026 Yuichiro Nakada / Project Lunaria
 *
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/.
 */

/*
 * * SPDX-License-Identifier: MPL-2.0
 * * Host presentation, input, boot card and launcher interfaces.
 */
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#if defined(__x86_64__) && defined(__GNUC__)
#include "thirdparty/cats_simd128.h"
#endif
#ifdef __cplusplus
extern "C" {
#endif

/* Boot card and launcher */
/* dynarmic's compile counters, from the GetBlock hook.  Returns true while the
 * card should stay on screen — the caller starts its presenter thread on the
 * first true.  Safe from any thread. */
bool luna_boot_jit_update(uint64_t compiles, uint64_t compile_ns);

/* Dex compilation.  The loader knows how many classes*.dex the package has,
 * and how large they are, before it opens the first — the one phase of boot
 * with a real denominator. */
void luna_boot_dex_total(int files, uint64_t bytes);
void luna_boot_dex_loaded(const char *path, uint32_t classes,
                          uint32_t methods, uint64_t bytes);

/* True while the card is published and has not been taken down.  The presenter
 * that draws it uses this to decide whether to run: the card has to be redrawn
 * for as long as it is on screen, not only while the JIT hook happens to be
 * firing.  Before this existed the card was presented about forty times in
 * total and then stood still for the rest of the boot — an animation nobody
 * ever saw finish. */
bool luna_boot_active(void);

/* Guest eglSwapBuffers.  Dismisses the card once dex is finished and the guest
 * has presented a couple of frames — the first is often blank while libUE4 is
 * still wiring up its renderer. */
void luna_boot_guest_presented(void);

/* Takes the card down for good. */
void luna_boot_finish(const char *why);

/* Installation/profile UI and native-window handoff. */
int luna_launcher_begin(const char *path);
void luna_launcher_progress(const char *stage, const char *file, uint64_t bytes, uint64_t total);
int luna_launcher_cancelled(void);
void luna_launcher_error(const char *heading, const char *detail);
int luna_launcher_choose(const char *package, const char *const *profiles, const char *const *labels,
                         size_t count, char *choice, size_t capacity);
/* One setting the launcher screen offers next to the application: a key of
 * lunaria.conf, what to call it, and its value (filled in by the caller,
 * edited by the person, read back).  `folder` adds a Browse button that picks
 * a directory. */
typedef struct luna_launcher_setting {
  const char *key, *label, *hint;
  int folder;
  int compact;      /* shares a row with the neighbouring compact settings */
  const char *const *choices; /* NULL-terminated values, or NULL for text */
  const char *const *choice_labels; /* optional display names for choices */
  char value[1024];
} luna_launcher_setting;

/* Started with no application: asks which to open and how this installation
 * is set up (path field, luna-ui's file dialog for Browse, drag-and-drop).
 * 0 with the application in `path` and `settings` as edited; -1 when
 * cancelled or there is no display to ask on. */
int luna_launcher_pick(char *path, size_t capacity,
                       luna_launcher_setting *settings, size_t count);
int luna_launcher_pick_named(char *path, size_t capacity, const char *title,
                             const char *note);
/* The same screen with the installed applications on top of it. Everything but
 * opening and starting one is done by the caller, who then shows it again. */
typedef struct luna_launcher_app {
  char package[256], label[256];
  char icon[4096];             /* a PNG, or "" */
  char data[4096];             /* where its data really is, or "" */
  char file[4096];             /* a recently opened file, not an installed application; or "" */
} luna_launcher_app;
enum luna_launcher_action {
  LUNA_LAUNCHER_OPEN, LUNA_LAUNCHER_INSTALL,             /* a file */
  LUNA_LAUNCHER_START, LUNA_LAUNCHER_START_PROFILE,      /* a package name, or a recent file */
  LUNA_LAUNCHER_FORGET,                                  /* a recent file */
  LUNA_LAUNCHER_SHORTCUT, LUNA_LAUNCHER_UNINSTALL, LUNA_LAUNCHER_UNINSTALL_DATA,
  LUNA_LAUNCHER_RELOAD                                   /* another data folder (the first setting) */
};
struct luna_launcher_home {
  const luna_launcher_app *apps;
  size_t count;
  const char *notice;          /* how the previous action went, or "" */
  int failed;
  enum luna_launcher_action action;
};
int luna_launcher_home(char *path, size_t capacity,
                       luna_launcher_setting *settings, size_t count, struct luna_launcher_home *home);
/* The progress card, for work between two of those screens. */
void luna_launcher_working(const char *stage, const char *file);
void luna_launcher_end(int keep_window);
void *luna_launcher_take_window(void);

/* APKPure discovery and streaming downloads, using the host HTTP client. */
#define APKPURE_RESULTS 8
struct apkpure_result {
  char package[256], title[256];
};
/* Return nonzero from progress to cancel. Called on the worker, never the UI. */
typedef int (*apkpure_progress)(void *, uint64_t, uint64_t);
int apkpure_package_valid(const char *name);
int apkpure_search_url(const char *query, char *url, size_t capacity);
int apkpure_parse_results(const char *html, struct apkpure_result *out, size_t capacity);
int apkpure_search(const char *query, struct apkpure_result *out, size_t capacity,
                   char *error, size_t error_size, apkpure_progress progress, void *context);
int apkpure_download(const char *package, const char *directory, char *path, size_t capacity,
                     char *error, size_t error_size, apkpure_progress progress, void *context);


/* The running app's profile: what exists, which is in use, a fresh name, and
 * starting over under another (returns only when it could not). */
const char *luna_apk_profile_current(void);
int luna_apk_profile_list(char (*names)[65], int max);
int luna_apk_profile_new_name(char *out, size_t cap);
int luna_apk_restart(const char *profile);
int luna_apk_restart_device(const char *name);
/* Installed applications: <root>/system/packages/<package>/. The result of a
 * commit is a PackageInstaller status; `message` says why. */
enum {
  LUNA_INSTALL_SUCCESS = 0, LUNA_INSTALL_INVALID = 4, LUNA_INSTALL_CONFLICT = 5, LUNA_INSTALL_STORAGE = 6
};
int luna_apk_install_commit(const char *root, const char *staging, char *package, size_t package_cap,
                            const char *installer, int inherit, char *message, size_t cap);
int luna_apk_installed_base(const char *root, const char *package, char *out, size_t cap);
int luna_apk_installed_each(const char *root, void (*visit)(const char *package, const char *base, void *), void *context);
int luna_apk_open_installed(const char *package);
/* Starts over with no APK, showing the launcher screen. */
int luna_apk_restart_launcher(void);
/* Optional Google packages and their account settings share the current
 * installation's data root. Windows are opened in a separate process. */
int luna_apk_google_services_installed(void);
int luna_apk_google_package_installed(const char *package);
int luna_apk_google_services_busy(void);
int luna_apk_google_services_open(int setup, const char *profile);
int luna_apk_google_profile_list(char (*names)[65], int max);
int luna_apk_google_profile_accounts(const char *profile);
int luna_apk_google_profile_create(char *out, size_t cap);
/* Retains the original archive, including splits, for component hosts. */
int luna_apk_system_archive(const char *package, char *out, size_t cap);
/* Caller owns the returned manifest service table. */
int luna_apk_service_manifest(const char *apk, char **services, char **providers, char *process, size_t cap);
int luna_apk_provider_manifest(const char *apk, const char *package, char **providers);
/* Cached installed-APK activity metadata. Caller owns the returned tables.
 * Pass NULL for filters when only activity rows are needed.
 * Rows: name|targetActivity|enabled|exported|processName|permission. */
int luna_apk_activity_manifest(const char *apk, const char *package,
                               char **activities, char **filters);

/* Touch input, keymaps and recording */
#define LUNA_TOUCH_MAX 10
typedef struct luna_touch_point {
  int id;
  float x, y;
} luna_touch_point;
typedef struct luna_touch_event {
  int action;
  float x, y; /* pointer zero, also used by legacy single-pointer producers */
  long long event_ms, down_ms;
  int pointer_count;
  luna_touch_point pointers[LUNA_TOUCH_MAX];
} luna_touch_event;
typedef struct luna_touch_state {
  int count;
  long long down_ms;
  luna_touch_point points[LUNA_TOUCH_MAX];
} luna_touch_state;
/* action: DOWN=0, UP=1, MOVE=2, CANCEL=3; id identifies a stable contact.
 * Returns a complete immutable Android event, including the lifting pointer
 * on POINTER_UP.  Pointer indices can change; pointer IDs do not. */
int luna_touch_update(luna_touch_state *, int id, int action, float x, float y,
                      long long now_ms, luna_touch_event *out);
int luna_event_count(const luna_touch_event *);
int luna_event_id(const luna_touch_event *, int index);
float luna_event_x(const luna_touch_event *, int index);
float luna_event_y(const luna_touch_event *, int index);
/* Axes of the virtual touchscreen; pressure is normalized to [0,1]. */
float luna_event_axis(const luna_touch_event *, int axis, int index);
#define LUNA_KEYMAP_BUTTONS 8
#define LUNA_KEY_POINTS 4      /* contacts one key can press at the same time */
#define LUNA_KEYMAP_MACROS 8
#define LUNA_MACRO_STEPS 24
#define LUNA_TIMED_MAX 256
/* button KEY x y [x y ...] [repeat=MS] [hold=MS]
 *   Every point is pressed together (a simultaneous tap).  With repeat= the
 *   points are tapped again every MS milliseconds while the key is held, each
 *   tap lasting hold= milliseconds.  x/y mirror the first point. */
typedef struct luna_key_binding {
  int key, held;
  float x, y;
  int npoints, id, repeat_ms, hold_ms, phase;
  float px[LUNA_KEY_POINTS], py[LUNA_KEY_POINTS];
  long long cycle_ms;
} luna_key_binding;
/* macro KEY step... [loop]
 *   A step is "x,y[|x,y...][/hold_ms]" (taps those points together) or
 *   "@ms" (waits).  The sequence runs once per press; "loop" keeps running it
 *   while the key is held. */
typedef struct luna_macro_step {
  int npoints, hold_ms, wait_ms;
  float x[LUNA_KEY_POINTS], y[LUNA_KEY_POINTS];
} luna_macro_step;
typedef struct luna_macro {
  int key, held, loop, nsteps, id, pending;
  unsigned down;                 /* contacts currently pressed, by offset */
  luna_macro_step steps[LUNA_MACRO_STEPS];
} luna_macro;
/* One cursor per running macro, kept in start order for equal deadlines. */
typedef struct luna_macro_cursor {
  long long at_ms;
  int macro;
  uint16_t step, offset;
} luna_macro_cursor;
typedef struct luna_keymap {
  int enabled, direction[4], stick_down, count, nmacros, nqueue;
  float stick_x, stick_y, radius;
  int walk_key, walk_held;
  float walk_radius;
  luna_key_binding buttons[LUNA_KEYMAP_BUTTONS];
  luna_macro macros[LUNA_KEYMAP_MACROS];
  int active_count;
  luna_macro_cursor active[LUNA_KEYMAP_MACROS];
} luna_keymap;
typedef void (*luna_keymap_emit)(void *, int id, int action, float x, float y);
/* Selection can come from the menu thread. The input pump takes a validated
 * replacement and releases old contacts before applying it. */
int luna_keymap_select(const char *path);
void luna_keymap_current(char *out, size_t capacity);
int luna_keymap_take(luna_keymap *out);
/* Profiles are ordinary normalized touch layouts; no guest-specific behavior. */
int luna_keymap_load(luna_keymap *, const char *profile);
/* Mouse inputs a keymap line can name (MOUSE3 = the wheel button, WHEELUP, WHEELDOWN). */
enum { LUNA_KEY_MOUSE3 = 1001, LUNA_KEY_WHEELUP = 1002, LUNA_KEY_WHEELDOWN = 1003 };
int luna_keymap_key(luna_keymap *, int key, int pressed, float width, float height,
                    luna_keymap_emit, void *);
void luna_keymap_release(luna_keymap *, float width, float height, luna_keymap_emit, void *);

/* Everything that happens on a clock rather than a key event: repeat taps,
 * macro steps and the replay of a recording.  Call it regularly from the
 * thread that delivers keys (it emits through the same callback). */
void luna_input_tick(luna_keymap *, float width, float height, luna_keymap_emit, void *);
/* Tests substitute the clock (milliseconds, monotonic). */
void luna_input_set_clock(long long (*now_ms)(void));

/* Recording keeps every touch contact, whatever produced it, as text lines
 * "ms id action x y" with x,y as fractions of the view, so a recording replays
 * at any resolution.  Replay goes through the emit callback and is not itself
 * recorded.  luna_input_record_event is safe from any thread. */
int luna_record_start(const char *path);
void luna_record_stop(void);
int luna_record_active(void);
void luna_record_event(int id, int action, float nx, float ny);
int luna_play_start(const char *path, int loop);
void luna_play_stop(void);
int luna_play_active(void);
void luna_record_last_path(char *out, size_t capacity);

/* BGRA <-> RGBA. Source and destination may be identical or unaligned. */
static inline void luna_swap_rb_generic(uint8_t *dst, const uint8_t *src, size_t count)
{
#if defined(__GNUC__) && __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
    typedef uint32_t pixels4 __attribute__((vector_size(16)));
    while (count >= 4) {
        pixels4 v;
        memcpy(&v, src, sizeof v);
        v = (v & 0xff00ff00u) | ((v & 0xffu) << 16) | ((v >> 16) & 0xffu);
        memcpy(dst, &v, sizeof v);
        src += sizeof v;
        dst += sizeof v;
        count -= 4;
    }
#endif
    for (size_t i = 0; i < count; ++i) {
        uint8_t r = src[4*i], b = src[4*i+2];
        dst[4*i] = b;
        dst[4*i+1] = src[4*i+1];
        dst[4*i+2] = r;
        dst[4*i+3] = src[4*i+3];
    }
}

#if defined(__x86_64__) && defined(__GNUC__)
__attribute__((target("ssse3")))
static inline void luna_swap_rb_groups(uint8_t *dst, const uint8_t *src, size_t count)
{
    const __m128i rb = _mm_setr_epi8(2,1,0,3, 6,5,4,7, 10,9,8,11, 14,13,12,15);
    while (count >= 4) {
        __m128i v = _mm_loadu_si128((const __m128i_u *)src);
        _mm_storeu_si128((__m128i_u *)dst, _mm_shuffle_epi8(v, rb));
        src += 16;
        dst += 16;
        count -= 4;
    }
    luna_swap_rb_generic(dst, src, count);
}
#endif

static inline void luna_swap_rb(uint8_t *dst, const uint8_t *src, size_t count)
{
#if defined(__x86_64__) && defined(__GNUC__)
    if (count >= 4 && CATS_SSSE3) {
        luna_swap_rb_groups(dst, src, count);
        return;
    }
#endif
    luna_swap_rb_generic(dst, src, count);
}

/* Framework windows and overlay */
/* Draws the overlay into the current context, immediately before the guest's
 * eglSwapBuffers.  A no-op until a window is pushed, so a title that never
 * shows one pays a branch per frame.  `w`/`h` are the surface's pixel size.
 *
 * This is the *application* screen: the guest's own windows with the input
 * method over them, composited onto the frame the guest has just drawn.  It
 * draws nothing while the boot card is up — the card is a screen of its own
 * and the two never share a frame. */
void luna_overlay_present(int w, int h);
/* False means contention skipped the required overlay. The compositor must
 * not swap its cleared/incomplete back buffer in that case. */
bool luna_overlay_present_checked(int w,int h,bool boot);

/* The boot card's screen, drawn by the card's own presenter.  It is the whole
 * display: it clears first and the guest's frame is not underneath it. */
void luna_overlay_present_boot(int w, int h);

/* True while at least one window is up.  Input routing asks this before
 * handing a touch to the guest. */
bool luna_overlay_active(void);
/* False once the overlay has presented a settled page: nothing on it moves by
 * itself, so only luna_overlay_wake() (a change from outside) needs a frame. */
bool luna_overlay_wants_frame(void);

/* True while a window from the guest's own View layer is up — a dialog, a
 * notification banner — as opposed to the emulator's status card or the IME.
 *
 * The compositor on a device draws such a window whether or not the
 * application is still rendering.  Here the overlay is drawn inside the
 * guest's eglSwapBuffers, so a guest that stops presenting takes its own
 * dialog off the screen with it — and a guest that is *waiting for the answer
 * to that dialog* can then never show it.  The frame pump uses this to put
 * the window up itself in that case. */
bool luna_overlay_guest_window_up(void);

/* Native game key mappings belong only to the focused surface window. */
void luna_overlay_set_native_input_focus(bool focused);
bool luna_overlay_guest_keys_captured(void);

/* Pointer/touch in surface pixels.  Returns true when the overlay consumed the
 * event, which is when the guest must not also see it. */
bool luna_overlay_pointer(double x, double y, int action);


/* Replaces the overlay document.  `css` may be NULL to keep the current sheet.
 * Passing NULL html takes the overlay down.  Safe to call from any thread: the
 * strings are copied and the document is parsed on the thread that presents.
 *
 * Guest widgets (dialogs, etc.) use this path.  While a guest document is up
 * it takes priority over the JIT status card below. */
void luna_overlay_set_document(const char *html, const char *css);
/* Moves one element of the published document (absolute left/top in px) without
 * republishing it; false when the document is not up or is about to be replaced. */
bool luna_overlay_move(const char *id, float left, float top);

/* The input method's panel (luna_ime.c).  It is a third layer, above both the
 * guest's widgets and the status card, because on a device the IME is its own
 * window and is composited over whatever the app has up — including a dialog.
 * NULL html takes it down. */
void luna_overlay_set_ime(const char *html, const char *css);

/* A Toast: a transient message above the application (and its dialogs) and
 * below the input method.  It never takes pointer input.  NULL html clears
 * it. */
void luna_overlay_set_toast(const char *html, const char *css);
/* The performance HUD: frame rate and frame times, process and busiest-thread
 * CPU, GPU busy and VRAM (DRM fdinfo), resident memory.  Off by default;
 * LUNARIA_HUD=1 or the Display menu turns it on.  Off, it costs one relaxed
 * load per guest present (luna_hud_frame) and nothing else. */
void luna_hud_frame(void);
void luna_hud_set(bool on);
bool luna_hud_shown(void);
/* Host guidance after a requested Google service cannot be bound.
 * Successful rebinding clears it. Guest return values are unchanged. */
void luna_overlay_google_service(const char *package, bool connected);
/* A resolved Google Activity could not be launched in its destination VM. */
void luna_overlay_google_activity(const char *package, bool started);

/* The emulator's own menu (right click): the topmost layer, over the boot
 * card too.  While a modal one is up every pointer event goes to it (a
 * non-modal one is a notice that lets touches through).  Its
 * elements' ids start with "luna-menu"; a click on one is handed to the menu
 * handler instead of the guest's click handler.  NULL html takes it down. */
void luna_overlay_set_menu(const char *html, const char *css, bool modal);
/* True for the modal context menu; a transient notice does not take input. */
bool luna_overlay_menu_showing(void);
typedef void (*luna_overlay_menu_fn)(const char *id);
void luna_overlay_set_menu_handler(luna_overlay_menu_fn fn);

/* The menu itself: screenshots, clipboard, sound, WebView engine/zoom, full
 * screen — built on the layer above, in the style of a macOS context menu. */
/* Opens the menu at a surface position (the window thread's right click).
 * w/h is the surface, to keep the menu on it. */
void luna_menu_open(double x, double y, int w, int h);
int luna_overlay_screenshot(const char *path);
/* A screenshot the menu asked for has been taken: only now may its notice appear. */
void luna_overlay_screenshot_taken(void);
void luna_menu_close(void);
/* Session-only execution control. The host compositor keeps running. */
bool luna_guest_paused(void);
void luna_guest_set_paused(bool paused);
/* Once per window-thread poll: expires the notice line. */
void luna_menu_tick(void);
/* F9 / F10: start or stop recording touch input; replay the last recording. */
void luna_input_record_toggle(void);
void luna_input_play_toggle(void);


/* Boot / JIT status card.  Shown only when no guest document is up, so a
 * terms-of-service dialog is never covered by "Translating ARM".  Does not
 * steal pointer input.  NULL html clears the card. */
void luna_overlay_set_status(const char *html, const char *css);

/* True while the status card (not a guest document) is what present() would
 * draw.  The mid-compile presenter uses this to decide whether a host swap
 * is showing the progress UI. */
bool luna_overlay_status_showing(void);

/* Called with the DOM id of an element the user clicked, from the thread that
 * presents the overlay.  The emulator's widget layer uses it to find the guest
 * View the element stands for. */
typedef void (*luna_overlay_click_fn)(const char *id);
void luna_overlay_set_click_handler(luna_overlay_click_fn fn);
/* Called on the presenting thread while a press is dragged past the touch slop:
 * (x, y) is where the finger is and (dx, dy) how far the *content* should move
 * (the opposite of the finger), since the last call.  The press then never
 * becomes a click.  The widget layer scrolls whatever scrollable view is under
 * the finger. */
typedef void (*luna_overlay_scroll_fn)(double x, double y, double dx, double dy);
void luna_overlay_set_scroll_handler(luna_overlay_scroll_fn fn);
/* Called on the presenting thread for pointer events within a WebView DOM
 * element. x/y are local image pixels; the receiver queues them for the
 * Android main looper. */
typedef void (*luna_overlay_web_pointer_fn)(const char *id,
    int x, int y, int action, long long event_ms);
void luna_overlay_set_web_pointer_handler(luna_overlay_web_pointer_fn fn);
typedef void (*luna_overlay_web_char_fn)(const char *id, uint32_t codepoint);
typedef void (*luna_overlay_web_key_fn)(const char *id, int key, int action, int mods);
typedef void (*luna_overlay_web_text_fn)(const char *id, const char *utf8);
void luna_overlay_set_web_text_handlers(luna_overlay_web_char_fn char_fn,
                                        luna_overlay_web_key_fn key_fn,
                                        luna_overlay_web_text_fn text_fn);
/* Host keyboard callbacks use these after a WebView was focused by touch. */
bool luna_overlay_web_char(uint32_t codepoint);
/* A WebView touched through the guest's own dispatch sets the browser
 * keyboard focus itself (the overlay pointer path never saw the press). */
void luna_overlay_web_focus_set(unsigned view);
void luna_overlay_web_focus_clear(unsigned view);
bool luna_overlay_host_key(int key, int action, int mods);
bool luna_overlay_host_char(uint32_t codepoint);
bool luna_overlay_web_key(int key, int action, int mods);
bool luna_overlay_web_text(const char *utf8);

/* Called on the presenting thread, with the document parsed and luna-ui's
 * state live, immediately before the frame is drawn.  It is the only place a
 * caller may touch luna-ui's element API.  The boot card updates its text and
 * its progress bar here rather than by republishing the document, which would
 * restart every CSS animation on the page. */
typedef void (*luna_overlay_frame_fn)(void);
void luna_overlay_set_frame_handler(luna_overlay_frame_fn fn);

/* Drawn by the window's compositor on its own thread and context rather than
 * inside a guest swap (see luna_boot.h). */
void luna_overlay_set_hosted(bool hosted);
/* Called on the compositor's thread before its first frame. */
void luna_overlay_bind_host_thread(void);

/* Called whenever something the overlay draws changes — a document, a
 * pointer event, a keystroke — so the compositor draws a frame for it. */
void luna_overlay_set_wake(void (*fn)(void));
void luna_overlay_wake(void);

/* A producer replaced an image file used by the guest document. The texture
 * cache is invalidated on the presenting thread, where the GL context lives. */
void luna_overlay_image_changed(const char *path);

/* Releases the GL objects and the document.  Safe to call without a context;
 * it only forgets state in that case. */
void luna_overlay_shutdown(void);
/* Install the shared font, clock and GL callbacks for a pre-guest luna-ui host. */
void luna_overlay_prepare_platform(void);

/* Decodes a PNG/JPEG/WebP-less image held in memory to 8-bit RGBA with the
 * decoder luna-ui already links; NULL when it cannot.  Free the result with
 * luna_overlay_image_free(). */
unsigned char *luna_overlay_image_decode(const void *data, size_t len,
    int *w, int *h);
void luna_overlay_image_free(unsigned char *pixels);
/* Copies one ARGB Bitmap generation. Pending updates of the same key coalesce
 * and are uploaded by the presenting thread; no image file or codec. */
bool luna_overlay_image_argb(const char *key,int width,int height,const uint32_t *pixels);
bool luna_overlay_image_rgba(const char *key,int width,int height,const uint8_t *rgba_top_down);
bool luna_overlay_image_argb_rect(const char *key,int width,int height,const uint32_t *pixels,
                                  int x0,int y0,int x1,int y1);
bool luna_overlay_image_size(const char *key,int *width,int *height);
void luna_overlay_image_forget(const char *key);
/* Native image consumers run on the compositor, without a VM lock. A successful
 * registration owns user until replacement/removal; callbacks must not use Java. */
typedef void (*luna_overlay_image_pull_fn)(void *user,const char *key,int64_t present_ns);
bool luna_overlay_image_source(const char *key,void *user,luna_overlay_image_pull_fn pull,
                               void (*release)(void *));
void luna_overlay_image_sources_remove(void *user);
bool luna_overlay_has_image_sources(void);
void luna_overlay_poll_image_sources(int64_t present_ns);


/* The width of one line of `text` at `px`, and the line height at `px`, in
 * the overlay's own type — what an Android TextView has to measure against
 * for the box the overlay then draws it in to fit.  Any thread; serialised
 * with the overlay's render. */
/* CPU text runs shared by Android measurement and Bitmap Canvas drawing. */
struct luna_text_glyph {
  const void *font,*font_data;
  uint32_t glyph,cluster;
  float x,y,advance,pixel_size;
};
struct luna_text_run {
  struct luna_text_glyph *glyphs;
  size_t count;
  float width;
  /* Unrounded baseline metrics of the faces actually used for this run. */
  float ascent,descent;
  bool missing;
};
struct luna_text_bitmap {
  unsigned char *coverage;
  int width,height,left,top;
  void *cache; /* owner entry while the coverage is shared; release with luna_overlay_free_glyph */
};
/* Immutable copied font data, cached until host shutdown. Zero is the system
 * face. Handles remain valid across platform-font reloads and glyph runs. */
uint32_t luna_overlay_font_load(const void *data,size_t size,int index);
/* Borrow the selected host system faces (regular, bold, CJK, mono). */
bool luna_overlay_system_font(unsigned role,const void **data,size_t *size);
/* direction: 0=automatic, 1=LTR, 2=RTL. */
bool luna_overlay_shape_font_direction(uint32_t font,const uint16_t *text,size_t length,float px,bool bold,int direction,struct luna_text_run *run);
/* Shape only [start,start+count), retaining the surrounding UTF-16 context.
 * Returned cluster offsets are relative to start. */
bool luna_overlay_shape_font_context(uint32_t font,const uint16_t *text,size_t length,size_t start,size_t count,float px,bool bold,int direction,struct luna_text_run *run);
bool luna_overlay_shape_font(uint32_t font,const uint16_t *text,size_t length,float px,bool bold,struct luna_text_run *run);
bool luna_overlay_shape_text(const uint16_t *text,size_t length,float px,bool bold,struct luna_text_run *run);
bool luna_overlay_raster_glyph(const struct luna_text_glyph *glyph,float px,struct luna_text_bitmap *bitmap);
void luna_overlay_free_glyph(struct luna_text_bitmap *bitmap);
/* At each UTF-16 boundary: bit 0 line opportunity, bit 1 grapheme boundary,
 * bit 2 mandatory line break. Caller supplies length+1 bytes. */
bool luna_overlay_text_breaks(const uint16_t *text,size_t length,const char *locale,unsigned char *breaks);
bool luna_overlay_text_breaks_config(const uint16_t *text, size_t length, const char *locale,
                                    int style, int word_style, unsigned char *breaks);
float luna_overlay_text_width(const char *text, float px, bool bold);
float luna_overlay_line_height(float px);
struct luna_overlay_font_metrics {
  float top, ascent, descent, bottom, leading;
};
/* Face metrics in Android's baseline coordinate system, without GL work. */
bool luna_overlay_font_metrics(uint32_t font,float px,bool bold,
                               struct luna_overlay_font_metrics *metrics);
bool luna_overlay_get_font_metrics(float px, bool bold,
                                   struct luna_overlay_font_metrics *metrics);

/* Input method */
/* What luna_ime_pump() reports, as a bitmask. */
enum {
  LUNA_IME_EV_TEXT   = 1 << 0,   /* the buffer changed */
  LUNA_IME_EV_ACCEPT = 1 << 1,   /* the editor action fired (Enter / OK) */
  LUNA_IME_EV_CANCEL = 1 << 2,   /* dismissed without accepting (Esc) */
};

/* Raises the input method over `initial`, with the Android input type the
 * field asked for (TYPE_* bits — the password variation is honoured) and the
 * field's own single/multi-line setting. */
/* `direct`: the field is visible Android UI that takes the typing itself; no panel is drawn. */
void luna_ime_show(const char *initial, int input_type, bool multiline, bool direct);
void luna_ime_set_direct(bool direct);
void luna_ime_hide(void);
bool luna_ime_active(void);

/* Height of the band the input method occupies on a surface `surface_h` tall,
 * in surface pixels; zero while it is down. */
int luna_ime_band_height(int surface_h);

/* Applies what the host queued and reports it.  `text_out` receives the
 * current contents (always NUL-terminated when cap > 0).  Returns a mask of
 * LUNA_IME_EV_*.  dvm main-looper thread. */
int luna_ime_pump(char *text_out, size_t cap);

/* Host event thread.  `key`/`action`/`mods` use luna-ui's numbering, which is
 * GLFW's, so the host callback can pass its arguments straight through. */
void luna_ime_key(int key, int scancode, int action, int mods);
void luna_ime_char(uint32_t codepoint);

/* Presenting thread, from luna_overlay_present() with the document parsed and
 * luna-ui live.  Drains the host queue into the <input> and reads it back.
 *
 * `document_reparsed` is true on the first frame after the overlay rebuilt its
 * DOM: the <input> is a new element then, holding the value the published
 * markup carried rather than what has been typed since, so that is the frame
 * on which the field has to be found, refilled and focused again. */
void luna_ime_frame(bool document_reparsed);

/* True when the overlay element `id` belongs to the input method — it has been
 * acted on, and the widget layer must not also look for a guest View behind
 * it.  Presenting thread. */
bool luna_ime_click(const char *id);

/* Host window compositor */
/* Starts the compositor on `native_window`.  The compositor creates its own
 * context — in a share group of its own, apart from the guest's — and its own
 * window surface; the caller must not make that window current anywhere.
 * False when it could not start — the caller then presents the way it did
 * without one. */
bool luna_comp_start(void *egl_display, void *egl_config, void *native_window);
/* Stop and join the display thread before VM or driver teardown. */
void luna_comp_stop(void);

/* True once started and running. */
bool luna_comp_active(void);
/* True when the compositor can publish the final window to QFKey. */
bool luna_comp_captures_qfkey(void);

/* Saves the next frame the compositor puts on screen to `path` (a .png): the
 * window as the user sees it, emulator UI included.  Any thread; the file is
 * written on the compositor's next present.  False when not running. */
bool luna_comp_shot(const char *path);

/* Capture the current window, preserving guest framebuffer and pack state. */
bool luna_snapshot_save_window(const char *path, int w, int h);

/* Guest side, on the thread and context that just finished the frame, with
 * the frame in the default framebuffer of the current draw surface (w x h).
 * Copies it into a free slot and queues it.  `swap_interval` is the guest's
 * eglSwapInterval. */
void luna_comp_submit(int w, int h, int swap_interval);
/* Copy the current ES2 framebuffer. False requests CPU readback. */
bool luna_comp_submit_es2(int w, int h, int swap_interval);
/* Metal can fall back to CPU readback until the drawable changes size. */
bool luna_comp_submit_metal(int w, int h, unsigned int framebuffer);
bool luna_comp_submit_framebuffer(int w, int h, int swap_interval, unsigned int framebuffer, bool top_first);

/* A frame that is already in host memory: `w` x `h` pixels of four bytes,
 * rows `stride` bytes apart, top row first (Vulkan's order).  `bgra` says the
 * bytes are B,G,R,A rather than R,G,B,A.  Any thread; the pixels are copied
 * before this returns.  With `swap_interval` 1 or more it waits, bounded,
 * while the previous frame has not been taken yet. */
void luna_comp_submit_pixels(int w, int h, const void *pixels, int stride,
                             bool bgra, int swap_interval);

/* FIFO Vulkan readback, tightly packed and top row first. The owner must
 * reclaim the mapping before its next GPU write or before unmapping it. */
void luna_comp_submit_mapping(int w, int h, const void *pixels, bool bgra);
void luna_comp_reclaim_mapping(const void *pixels);

/* Acquire tightly packed RGBA storage for GL readback. The producer owns
 * the returned buffer until it submits it, even if the compositor stops. */
uint8_t *luna_comp_begin_readback(int w, int h, int swap_interval);
void luna_comp_end_readback(int w, int h, uint8_t *pixels, bool top_first);

/* Something the compositor draws besides the guest's frame changed (a
 * document, a keystroke, a pointer event): draw a frame soon. */
void luna_comp_wake(void);

/* Frames the compositor has put on screen. */
unsigned long long luna_comp_frames(void);

#ifdef __cplusplus
}
#endif

/* AHardwareBuffer_Format sizes for ANativeWindow CPU buffers.  Zero means
 * this build cannot hand out a buffer for that format. */
static inline unsigned android_pixel_bytes(unsigned format)
{
  switch (format) {
  case 1:
  case 2:
    return 4; /* RGBA_8888, RGBX_8888 */
  case 3:
    return 3; /* RGB_888 */
  case 4:
    return 2; /* RGB_565 */
  default:
    return 0;
  }
}

/* Widen `count` pixels to the RGBA8888 the host texture upload wants. */
static inline void android_pixels_rgba(uint8_t *out, const uint8_t *in,
                                       size_t count, unsigned format)
{
  if (format == 4) {
    for (size_t i = 0; i < count; ++i, in += 2, out += 4) {
      unsigned pixel = in[0] | ((unsigned)in[1] << 8);
      unsigned r = pixel >> 11, g = (pixel >> 5) & 63, b = pixel & 31;
      out[0] = (uint8_t)((r << 3) | (r >> 2));
      out[1] = (uint8_t)((g << 2) | (g >> 4));
      out[2] = (uint8_t)((b << 3) | (b >> 2));
      out[3] = 255;
    }
    return;
  }
  unsigned bytes = android_pixel_bytes(format);
  if (!bytes) return;
  for (size_t i = 0; i < count; ++i, in += bytes, out += 4) {
    out[0] = in[0];
    out[1] = in[1];
    out[2] = in[2];
    out[3] = format == 1 ? in[3] : 255;
  }
}

#ifdef LUNA_GL_SNAPSHOT
#include <stdio.h>
#include <limits.h>
#include <stdlib.h>
#include <string.h>
#include <zlib.h>
#ifdef _WIN32
#include "lunaria_os.h"
#endif

#if defined(__x86_64__) && defined(__GNUC__)
/* Pack four RGBA pixels per shuffle. The next group or the scalar tail
 * overwrites the four spare bytes, so leave at least two pixels. */
__attribute__((target("ssse3")))
static inline void snapshot_rgb_groups(uint8_t *dst, const uint8_t *src, size_t groups)
{
  const __m128i rgb = _mm_setr_epi8(0,1,2, 4,5,6, 8,9,10, 12,13,14, -1,-1,-1,-1);
  for (size_t i = 0; i < groups; ++i) {
    __m128i pixels = _mm_loadu_si128((const __m128i_u *)(src + i * 16));
    _mm_storeu_si128((__m128i_u *)(dst + i * 12), _mm_shuffle_epi8(pixels, rgb));
  }
}
#endif

/* Prefix an RGB row with the PNG filter byte. With in-place GL input,
 * shifting the first pixel right makes the remaining writes safe. */
static inline void snapshot_rgb_row(uint8_t *dst, const uint8_t *src, size_t width)
{
  memmove(dst + 1, src, 3);
  dst[0] = 0;
  dst += 4;
  src += 4;
  --width;
#if defined(__x86_64__) && defined(__GNUC__)
  if (width >= 6 && CATS_SSSE3) {
    size_t groups = (width - 2) / 4;
    snapshot_rgb_groups(dst, src, groups);
    dst += groups * 12;
    src += groups * 16;
    width -= groups * 4;
  }
#endif
  /* The next pixel overwrites the fourth byte. Never write beyond RGB. */
  for (; width > 1; --width, src += 4, dst += 3) {
    uint32_t pixel;
    memcpy(&pixel, src, sizeof pixel);
    memcpy(dst, &pixel, sizeof pixel);
  }
  if (width) memmove(dst, src, 3);
}

static inline FILE *luna_snapshot_open(const char *path)
{
#ifdef _WIN32
  return luna_file_fopen(path, "wb");
#else
  return fopen(path, "wb");
#endif
}

static inline void png_u32(uint8_t *out, uint32_t value)
{
  out[0] = (uint8_t)(value >> 24);
  out[1] = (uint8_t)(value >> 16);
  out[2] = (uint8_t)(value >> 8);
  out[3] = (uint8_t)value;
}

static inline bool png_chunk(FILE *fp, const char *tag, const uint8_t *data, unsigned n)
{
  uint8_t head[8], tail[4];
  png_u32(head, n);
  memcpy(head + 4, tag, 4);
  uLong crc = crc32(0, head + 4, 4);
  if (n) crc = crc32(crc, data, n);
  png_u32(tail, (uint32_t)crc);
  return fwrite(head, 1, sizeof head, fp) == sizeof head &&
         (!n || fwrite(data, 1, n, fp) == n) &&
         fwrite(tail, 1, sizeof tail, fp) == sizeof tail;
}

enum { LUNA_PNG_CHUNK = 32768 };

static inline bool luna_png_begin(FILE *fp, int w, int h)
{
  static const uint8_t sig[] = { 137, 'P', 'N', 'G', 13, 10, 26, 10 };
  uint8_t ihdr[13] = { [8] = 8, [9] = 2 };
  png_u32(ihdr, (unsigned)w);
  png_u32(ihdr + 4, (unsigned)h);
  return fwrite(sig, 1, sizeof sig, fp) == sizeof sig && png_chunk(fp, "IHDR", ihdr, sizeof ihdr);
}

/* Keep one deflate stream across all scanlines and IDAT chunks. */
static inline bool luna_png_row(FILE *fp, z_stream *z, uint8_t *out, uint8_t *row, unsigned size, bool last)
{
  z->next_in = row;
  z->avail_in = size;
  do {
    int rc = deflate(z, last ? Z_FINISH : Z_NO_FLUSH);
    if (rc != Z_OK && rc != Z_STREAM_END) return false;
    if (!z->avail_out || rc == Z_STREAM_END) {
      if (!png_chunk(fp, "IDAT", out, LUNA_PNG_CHUNK - z->avail_out)) return false;
      z->next_out = out;
      z->avail_out = LUNA_PNG_CHUNK;
    }
    if (rc == Z_STREAM_END) return png_chunk(fp, "IEND", NULL, 0);
  } while (z->avail_in || last);
  return true;
}

struct luna_snapshot_result { bool shot, dump; };

struct snapshot_output {
  FILE *file;
  z_stream z;
  uint8_t *compressed;
  bool ok;
};

static inline void snapshot_begin(struct snapshot_output *out, const char *path, int w, int h)
{
  if (!path) return;
  const char *ext = strrchr(path, '.');
  if (ext && !strcmp(ext, ".png")) {
    out->compressed = malloc(LUNA_PNG_CHUNK);
    if (!out->compressed || deflateInit(&out->z, 6) != Z_OK) return;
    out->z.next_out = out->compressed;
    out->z.avail_out = LUNA_PNG_CHUNK;
    out->file = luna_snapshot_open(path);
    out->ok = out->file && luna_png_begin(out->file, w, h);
  } else {
    out->file = luna_snapshot_open(path);
    out->ok = out->file && fprintf(out->file, "P6\n%d %d\n255\n", w, h) > 0;
  }
}

static inline bool snapshot_end(struct snapshot_output *out)
{
  if (out->file && fclose(out->file)) out->ok = false;
  if (out->z.state) deflateEnd(&out->z);
  free(out->compressed);
  return out->ok;
}

struct snapshot_stats {
  uint8_t center[4];
  unsigned nonzero, max_sum;
};

/* A NULL source reads the current framebuffer with tight RGBA packing.
 * Both writers consume the same top-down RGB row, independently of errors. */
static inline struct luna_snapshot_result snapshot_write_rows(int w, int h, const uint8_t *rgba,
    bool bottom_up, const char *shot, const char *dump, struct snapshot_stats *stats)
{
  enum { STRIP_BYTES = 256 * 1024 };
  struct luna_snapshot_result ok = {0};
  if ((!shot && !dump) || w <= 0 || h <= 0 ||
      (size_t)w > SIZE_MAX / 4 / (size_t)h || (unsigned)w > (UINT_MAX - 1) / 3) return ok;
  size_t stride = (size_t)w * 4;
  unsigned rgb = (unsigned)w * 3;
  /* Limit readback storage independently of resolution. */
  int rows = STRIP_BYTES / stride;
  if (!rows) rows = 1;
  if (rows > 64) rows = 64;
  if (rows > h || rgba) rows = h;
  /* A GL row has room for the PNG filter and RGB bytes even at width 1.
   * Only caller-owned input needs a separate output row. */
  uint8_t *scratch = rgba ? malloc((size_t)rgb + 1) : calloc(rows, stride);
  if (!scratch) return ok;

  struct snapshot_output outputs[2] = {0};
  bool same = shot && dump && !strcmp(shot, dump);
  snapshot_begin(&outputs[0], shot, w, h);
  if (!same) snapshot_begin(&outputs[1], dump, w, h);

  for (int y = 0; y < h && (outputs[0].ok || outputs[1].ok);) {
    int count = h - y < rows ? h - y : rows;
    int first = bottom_up ? h - y - count : y;
    if (!rgba) glReadPixels(0, first, w, count, GL_RGBA, GL_UNSIGNED_BYTE, scratch);
    for (int i = 0; i < count; ++i, ++y) {
      int index = bottom_up ? count - 1 - i : i;
      uint8_t *row = rgba ? scratch : scratch + (size_t)index * stride;
      const uint8_t *src = rgba ? rgba + (size_t)(first + index) * stride : row;
      if (stats) {
        if (first + index == h / 2)
          memcpy(stats->center, src + (size_t)(w / 2) * 4, 4);
        for (int x = 0; x < w; ++x) {
          const uint8_t *p = src + (size_t)x * 4;
          unsigned sum = p[0] + p[1] + p[2];
          stats->nonzero += sum != 0;
          if (sum > stats->max_sum) stats->max_sum = sum;
        }
      }
      snapshot_rgb_row(row, src, w);
      for (int k = 0; k < 2; ++k) {
        struct snapshot_output *out = &outputs[k];
        if (!out->ok) continue;
        out->ok = out->compressed
            ? luna_png_row(out->file, &out->z, out->compressed, row, rgb + 1, y == h - 1)
            : fwrite(row + 1, 1, rgb, out->file) == rgb;
      }
    }
  }
  ok.shot = snapshot_end(&outputs[0]);
  ok.dump = same ? ok.shot : snapshot_end(&outputs[1]);
  free(scratch);
  return ok;
}

static inline struct luna_snapshot_result luna_snapshot_write(int w, int h, const uint8_t *rgba,
    bool bottom_up, const char *shot, const char *dump)
{
  return snapshot_write_rows(w, h, rgba, bottom_up, shot, dump, NULL);
}

#ifdef GL_ES_VERSION_3_0
/* The guest may have left a PBO bound or requested padding/skips. */
static inline bool snapshot_framebuffer(const char *path, int w, int h, GLuint fbo, bool diagnostics)
{
  if (!path || w <= 0 || h <= 0) return false;
  const char *version = (const char *)glGetString(GL_VERSION);
  bool es2 = version && !strncmp(version, "OpenGL ES 2.", 12);
  GLenum target = es2 ? GL_FRAMEBUFFER : GL_READ_FRAMEBUFFER;
  const GLenum pack[] = {GL_PACK_ALIGNMENT, GL_PACK_ROW_LENGTH, GL_PACK_SKIP_ROWS, GL_PACK_SKIP_PIXELS};
  GLint saved[4], read, draw = 0, buffer = 0, source = GL_BACK;
  glGetIntegerv(es2 ? GL_FRAMEBUFFER_BINDING : GL_READ_FRAMEBUFFER_BINDING, &read);
  if (!es2) {
    glGetIntegerv(GL_PIXEL_PACK_BUFFER_BINDING, &buffer);
    glBindBuffer(GL_PIXEL_PACK_BUFFER, 0);
  }
  int n = es2 ? 1 : 4;
  for (int i = 0; i < n; ++i) {
    glGetIntegerv(pack[i], &saved[i]);
    glPixelStorei(pack[i], i ? 0 : 4);
  }
  uint8_t prev[4] = {0};
  if (diagnostics) {
    glGetIntegerv(GL_FRAMEBUFFER_BINDING, &draw);
    if ((GLuint)read != fbo)
      glReadPixels(w / 2, h / 2, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, prev);
  }
  glBindFramebuffer(target, fbo);
  if (!es2) glGetIntegerv(GL_READ_BUFFER, &source);
  struct snapshot_stats stats = {0};
  bool ok = source != GL_NONE && glCheckFramebufferStatus(target) == GL_FRAMEBUFFER_COMPLETE &&
      snapshot_write_rows(w, h, NULL, true, path, NULL, diagnostics ? &stats : NULL).shot;
  glBindFramebuffer(target, (GLuint)read);
  for (int i = 0; i < n; ++i) glPixelStorei(pack[i], saved[i]);
  if (!es2) glBindBuffer(GL_PIXEL_PACK_BUFFER, (GLuint)buffer);
  if (diagnostics && ok) {
    const uint8_t *c = stats.center;
    if ((GLuint)read == fbo) memcpy(prev, c, 4);
    fprintf(stderr, "[egl] screenshot -> %s (%dx%d) fb_draw=%d fb_read=%d "
                    "c_prev=%u,%u,%u,%u c0=%u,%u,%u,%u nz=%u maxsum=%u\n",
            path, w, h, draw, read, prev[0], prev[1], prev[2], prev[3],
            c[0], c[1], c[2], c[3], stats.nonzero, stats.max_sum);
  }
  return ok;
}
#endif
#endif /* LUNA_GL_SNAPSHOT */

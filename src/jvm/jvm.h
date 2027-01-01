/*
 * Copyright © 2026 Yuichiro Nakada / Project Lunaria
 *
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/.
 */

#pragma once

#include "jni.h"
#include "../luna_boot.h"
#include <stdarg.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>

/* The emulated device profiles have a portrait-natural panel.  Sensor/user
 * orientations without an actual sensor select the normal orientation. */
static inline int lunaria_orientation_rotation(long orientation)
{
  switch (orientation) {
  case 0:
  case 6:
  case 11:
    return 1; /* landscape */
  case 8:
    return 3;                  /* reverse landscape */
  case 9:
    return 2;                  /* reverse portrait */
  default:
    return 0;
  }
}

/* Shared primitive descriptor names for JNI and dex callers. */
static inline const char *luna_java_primitive_name(const char *desc)
{
  if (!desc || !desc[0] || desc[1]) return NULL;
  switch (desc[0]) {
  case 'Z':
    return "boolean";
  case 'B':
    return "byte";
  case 'C':
    return "char";
  case 'S':
    return "short";
  case 'I':
    return "int";
  case 'J':
    return "long";
  case 'F':
    return "float";
  case 'D':
    return "double";
  case 'V':
    return "void";
  default:
    return NULL;
  }
}

/* Host stubs take `va_list` and treat a null/empty list as "no arguments".
 * Darwin and x86_64 Linux expose va_list as a pointer (or an array that decays
 * to one), so `!ap` works.  AArch64 Linux uses a five-field struct, so the
 * Call*MethodA bridge passes a zeroed va_list instead of a null pointer. */
#if defined(__aarch64__) && !defined(__APPLE__)
static inline int jvm_va_has_args(va_list ap)
{
  va_list empty;
  memset(&empty, 0, sizeof empty);
  return memcmp(&ap, &empty, sizeof(va_list)) != 0;
}
#define JVM_VA_HAS_ARGS(ap) jvm_va_has_args(ap)
#else
#define JVM_VA_HAS_ARGS(ap) (!!(ap))
#endif

/* Android 実機の getPackageCodePath() / ApplicationInfo.sourceDir は APK ファイル
 * パスを返す。the native APK launcher は展開先を ANDROID_PACKAGE_CODE_PATH に置くので、
 * JNI では ANDROID_APK_FILE を優先する。 */
static inline const char *lunaria_apk_mount_path(void)
{
  const char *apk = getenv("ANDROID_APK_FILE");
  if (apk && *apk)
    return apk;
  return getenv("ANDROID_PACKAGE_CODE_PATH");
}

/* The Android platform version this emulator presents.
 *
 * It has to be one number: an app reads it through Build.VERSION.SDK_INT,
 * through the `ro.build.version.sdk` system property from native code, and
 * through ApplicationInfo.targetSdkVersion, and it compares what it gets.  It
 * used to be spelled out separately in four places — 31 in the JNI stubs, 31
 * in the dvm and arm_exec property tables, and 15 in the host libc shim — so a
 * guest that asked twice could be told two different things.
 *
 * LUNARIA_SDK_INT overrides it (LUNARIA_ANDROID_RELEASE overrides the matching
 * release string), which is how you check whether a behaviour is gated on the
 * platform version rather than broken.  The default is Android 12, which is
 * also the oldest level the runtime is built to answer for: below it the
 * platform APIs the stubs implement no longer match what an app of that
 * vintage expects, so a lower setting is a diagnostic, not a configuration. */
#define LUNARIA_SDK_INT_DEFAULT 31   /* Android 12 */
#define LUNARIA_SDK_INT_FLOOR   31   /* Android 12 — supported floor */

int lunaria_sdk_int(void);
int lunaria_app_min_sdk(void);
int lunaria_app_target_sdk(void);
const char *lunaria_android_release(void);

/* The device this emulator reports itself as.
 *
 * A device identity is not a free-form label: `ro.product.model`,
 * `ro.product.device`, `ro.board.platform`, `ro.hardware`, the build id and
 * the fingerprint all have to describe one machine that was actually built and
 * shipped, and the platform level has to be one that machine shipped with.
 * Naming a device that has never existed ("Lunaria" on a board called
 * "lunaria") is internally consistent and still describes nothing -- which is
 * what any library that knows what phones exist is looking for.
 *
 * So the identity is a profile, chosen with LUNARIA_DEVICE and defaulting to a
 * real retail device.  Individual fields can be overridden one at a time; the
 * build id, DISPLAY and the fingerprint are assembled from whatever the
 * profile finally says, so an override cannot make them disagree. */
struct lunaria_device {
  const char *key;             /* LUNARIA_DEVICE selector */
  const char *manufacturer;    /* ro.product.manufacturer / Build.MANUFACTURER */
  const char *brand;           /* ro.product.brand */
  const char *model;           /* ro.product.model */
  const char *name;            /* ro.product.name */
  const char *device;          /* ro.product.device */
  const char *board;           /* ro.product.board */
  const char *platform;        /* ro.board.platform */
  const char *hardware;        /* ro.hardware */
  const char *build_id;        /* ro.build.id */
  const char *incremental;     /* ro.build.version.incremental */
  const char *security_patch;  /* ro.build.version.security_patch */
  const char *sensor_vendor;   /* the IMU's maker, for ASensor_getVendor */
  const char *accel_name;
  const char *gyro_name;
  int         sdk;             /* the level this build actually shipped with */
  /* The panel this machine was built with, in its natural (portrait)
   * orientation, and the density the build declares for it
   * (ro.sf.lcd_density).  A device's screen is a property of the device, so
   * it belongs in the same row as the board and the build id: a profile that
   * claims to be a Pixel 6 while reporting some other display describes a
   * machine nobody shipped, and an app that reads both notices.
   *
   * The emulator does not have to open a window that large — see
   * LUNARIA_SCALE in arm_exec.cpp, which shrinks the panel and its density
   * together, the way `wm size` / `wm density` do on a device. */
  int         screen_w;        /* px, short side  */
  int         screen_h;        /* px, long side   */
  int         density;         /* dpi             */
};

/* The emulated display, after LUNARIA_SCALE / LUNARIA_WIDTH / LUNARIA_HEIGHT /
 * LUNARIA_DPI and the app's requested orientation have been applied.  One
 * answer for the whole process: AConfiguration, DisplayMetrics, the EGL
 * surface and the window are all views of this. */
struct lunaria_screen {
  int width;      /* px, as oriented */
  int height;     /* px, as oriented */
  int density;    /* dpi             */
  int rotation;   /* Surface.ROTATION_* relative to the natural panel */
};
const struct lunaria_screen *lunaria_screen(void);

/* The display's refresh rate, LUNARIA_REFRESH_HZ.  A frame pacer (Swappy) reads
 * it through Display, Display.Mode and AChoreographer and compares them, so all
 * of them take it from here.  It shows a frame on a refresh only: at 60 Hz one
 * that took 34 ms lasts for three of them, 50 ms, at 120 Hz for five, 42 ms. */
static inline int lunaria_refresh_hz(void)
{
  const char *e = getenv("LUNARIA_REFRESH_HZ");
  const int hz = e ? atoi(e) : 0;
  return hz >= 30 && hz <= 240 ? hz : 60;
}

/* The active profile, after LUNARIA_DEVICE and the per-field overrides. */
const struct lunaria_device *lunaria_device(void);
/* Every built-in profile, for `--devices`-style listing.  NULL-terminated. */
const struct lunaria_device *const *lunaria_device_list(void);

/* Android system properties, and the only place they are decided.
 * android.os.Build is a view of this table (see jni_stubs.c), and so are
 * SystemProperties.get() in the bytecode VM and __system_property_get() in
 * the ARM SVC layer.  Returns "" for a property this device does not have. */
const char *lunaria_android_property(const char *name);
/* Property names in enumeration order; NULL marks the end. */
const char *lunaria_android_property_name(size_t index);

/* Shared guest topology for Java, libc, procfs, sysfs and affinity masks. */
unsigned lunaria_cpu_count(void);
const char *lunaria_cpuinfo_path(int arm64);
const char *lunaria_cpu_sysfs_path(unsigned cpu, const char *attribute);

/* Android settings shared by native JNI and dex. NULL means unset. */
const char *lunaria_android_setting(const char *table, const char *name);

/* Where this install lives, spelled the way a device spells it.
 *
 * Everything the guest is told about its own package has to agree: an app
 * that reads sourceDir, getPackageCodePath() and dl_iterate_phdr() gets three
 * views of one file.  Handing any of them a
 * /tmp/lunaria-cache path describes a process no Android install could
 * produce.  map_guest_path() resolves these back to the staged copies, so the
 * canonical spelling opens as well as the host one did. */
const char *lunaria_android_apk_path(void);        /* .../base.apk */
const char *lunaria_android_apk_dir(void);         /* opaque installd directory */
const char *lunaria_android_native_lib_path(void); /* .../lib/arm64, or lib/arm for a 32-bit app */
const char *lunaria_android_data_path(void);       /* /data/data/<pkg> */

/* The installed-package registry of the Android device Lunaria presents.
 * PackageManager, ActivityManager and the device shell all answer from this
 * one ledger; two of them disagreeing is itself something an app can detect.
 *
 * The ledger itself is src/jvm/packages.c: what it holds is a property of the
 * installation, so it is configured in lunaria.conf (LUNARIA_PACKAGES,
 * LUNARIA_PACKAGES_EXTRA) rather than derived from the running app. */
enum {
  /* `flags` below is ApplicationInfo.flags exactly as the guest is handed
   * it, so the bits are the framework's.  FLAG_SYSTEM is the one the
   * emulator itself tests (`pm list packages -s|-3`). */
  LUNARIA_APP_FLAG_SYSTEM = 1u
};

struct lunaria_android_package {
  const char *name;
  const char *source_dir;
  const char *data_dir;
  /* Never empty on a device: a platform package's native libraries live in
   * /system/lib64 and an installed app's in its own lib directory.  An empty
   * one is visible to any caller that builds a path out of it -- NMSS opens
   * nativeLibraryDir + "/libnmsssa.so" and greps `pm list packages -f` for
   * the same string. */
  const char *lib_dir;
  int uid;
  int flags;
  int min_sdk;
  int target_sdk;
  /* PackageInfo.versionName/versionCode of a ledger package.  NULL for the
   * running app, whose version comes from its own manifest. */
  const char *version_name;
  int version_code;
};

/* Device-owned unknown-source trust, separate from app-owned preferences.
 * Only the system settings implementation may change it. Unset means denied. */
int lunaria_android_install_source_allowed(const char *package_name);
int lunaria_android_install_source_set_allowed(const char *package_name, int allowed);

size_t lunaria_android_package_count(void);
int lunaria_android_package_at(size_t index,
                               struct lunaria_android_package *out);
int lunaria_android_package_find(const char *name,
                                 struct lunaria_android_package *out);
int lunaria_android_system_package_uid(const char *package);
const char *lunaria_android_package_uid_name(int uid, char *buffer, size_t capacity);
/* Adds an installed package to the ledger (a peer's package, learned over
 * Binder), with its APK at `host_apk` shown at its sourceDir.  A name already
 * present is kept unchanged. */
int lunaria_android_package_install(const char *name, uint32_t uid, const char *host_apk);
/* The same after an update: what was known of the package is replaced. */
int lunaria_android_package_update(const char *name, uint32_t uid, const char *host_apk);
/* The uid an installed application has, in its own process and for others. */
uint32_t lunaria_android_installed_uid(const char *name);
/* Immutable manifest metadata read by the package registry when installing an APK. */
int luna_apk_package_version(const char *apk, const char *package, int *code,
                             char *name, size_t cap, int *min_sdk, int *target_sdk);

/* Package visibility, as Android 11 defines it for PackageManager queries.
 *
 * An app that targets API 30 or later sees only itself, the packages its
 * manifest <queries> names, and the always-queryable platform packages --
 * unless it holds QUERY_ALL_PACKAGES.  The device shell and the registry
 * itself are not filtered; only what an app is allowed to observe is.
 *
 * Returns non-zero when the running app may see `record`. */
int lunaria_android_package_visible(const struct lunaria_android_package *record);

struct jvm_string {
  const char *data;
  size_t size;
  bool heap; // if on heap, then `data` should be freed
};

/* Managed and JNI array handles have separate lifetimes. A primitive
 * payload crossing the bridge outlives either handle independently. */
struct jvm_array_storage {
  void *data;
  unsigned refs;
};

static inline void jvm_array_storage_release(void *ptr)
{
  struct jvm_array_storage *storage = (struct jvm_array_storage *)ptr;
  if (__atomic_sub_fetch(&storage->refs, 1u, __ATOMIC_ACQ_REL) == 0) {
    free(storage->data);
    free(storage);
  }
}

struct jvm_array {
  void *data;
  size_t element_sz, size; // `size` == in elements, `size * element_sz` for bytes
  bool reference_elements;
  struct jvm_array_storage *storage;
};

struct jvm_class {
  struct jvm_string name;
};

struct jvm_method {
  jclass klass;
  struct jvm_string name, signature;
  /* Stored in the space already reserved for MotionEvent in the union.
   * NULL is a cached DEX fallback. A new DEX invalidates it lazily. */
  void *stub;
  unsigned stub_epoch;
  bool resolved;
};

struct jvm_object {
  jclass this_klass;

  union {
    struct jvm_array array;
    struct jvm_method method;
    struct jvm_class klass;
    struct jvm_string string;
    luna_touch_event motion;
  };

  enum jvm_object_type {
    JVM_OBJECT_NONE,
    JVM_OBJECT_OPAQUE,
    JVM_OBJECT_ARRAY,
    JVM_OBJECT_METHOD,
    JVM_OBJECT_CLASS,
    JVM_OBJECT_STRING,
    JVM_OBJECT_MOTION,
    JVM_OBJECT_LAST,
  } type;

  /* Outstanding references; creation counts as one.  DeleteLocalRef and
   * DeleteGlobalRef were no-ops, so every handle an app made leaked until
   * the table filled and the process aborted.  Only the two types an app
   * allocates without bound — arrays and strings — release their slot when
   * this reaches zero (see jvm_deref_object()).  Classes and methods are
   * interned and must keep their identity for the process lifetime, and
   * opaque objects back the singleton stubs in jni_stubs.c, which cache the
   * jobject in a `static` and would dangle if the slot were recycled.  The
   * DVM-to-native bridge explicitly releases the opaque locals it created
   * once that native call returns (jvm_release_bridge_local). */
  int refs;
  int array_refs; /* Strong array edges, excluded from JNI-local ownership. */
  int global_refs; /* JNI global ownership, included in refs. */
  int bridge_pending; /* Bridge-held local refs not yet released or deleted by native code. */
  bool bridge_owned; /* Opaque bridge instances are reclaimable at zero refs. */
  bool weak_pinned;   /* Kept alive past its last strong reference only because a weak global names it. */

  /* JNI MonitorEnter/Exit state.  Access is serialized by the bridge's
   * monitor mutex; the small owner token avoids depending on pthread_t's
   * representation in this public C structure. */
  uint64_t monitor_owner;
  uint32_t monitor_depth;
  uint32_t intern_prev; /* Previous slot + 1, or zero at the bucket head. */
};

struct jvm_native_method {
  struct jvm_method method;
  void *function;
};

struct jvm_local_state;
struct jvm {
  struct jvm_cached_ref *cached_refs;
  struct jvm_local_state *local_states;
  // [0] object is created on `jvm_init` and it's a class object for defining the class of a class
  // every class object's `this_class` member points back to [0], causing recursion.
  // Every other object or class definition is created lazily as needed, only [0] is special.
  // `jobject`'s we return through JNI are actually (index+1) to this array, not pointers.
  struct jvm_object objects[65536];
  /* Weak handles occupy a disjoint, guest-pointer-width-safe namespace.
   * A generation prevents a recycled object slot from reviving a weak ref. */
  uint64_t object_generation[65536];
  /* Live weak handles naming each slot's current tenant (see jvm_weak_ref_count). */
  uint16_t object_weak_refs[65536];
  struct jvm_weak_ref {
    jobject target;
    uint64_t generation;
    bool used;
  } *weak_refs;
  size_t weak_capacity, next_weak;

  // Rotating free-slot hint for jvm_add_object(): allocation resumes here
  // instead of rescanning the whole table from index 0 on every call.
  size_t next_object;
  size_t live_objects;
  uint64_t object_allocations;

  // Native methods registered by the application.
  // Nothing special, but there's no need to access this array either really.
  // You can use `jvm_get_native_method` instead.
  struct jvm_native_method methods[255];

  // These hold the function pointers for our JNI implementation.
  struct JNINativeInterface native;
  struct JNIInvokeInterface invoke;

  // JNI's api is weird.. pointer to a reference of a struct, OK!
  // Developers have to dereference these pointers to call methods from an ... reference.
  // NOTE: These are pointers, and JNI interface passes pointers to these pointers!
  JNIEnv env; // points to native
  JavaVM vm; // points to invoke

  /* The pending JNI exception.  A JNI caller finds out that a call failed by
   * asking ExceptionCheck()/ExceptionOccurred(), not by the return value —
   * ClassLoader.loadClass() answering "null, and no exception" tells the
   * caller the class loaded and *is* null, which is not a thing that can
   * happen on a device.  libswappy reads exactly this to decide whether to
   * fall back to its own embedded dex. */
  jthrowable pending_exception;
  char pending_exception_class[128];
  char pending_exception_msg[256];

  /* Hash index over the interned object types (see jvm_find_object): chains
   * of slot numbers + 1, 0 ending a chain. */
  uint32_t intern_head[65536];
  uint32_t intern_next[65536];
  uint32_t intern_hash[65536];
  size_t object_limit; /* One past the highest slot ever allocated. */
};

/* Raise a JNI exception of `class_name` ("java/lang/ClassNotFoundException")
 * with `msg`, as ThrowNew would.  Safe to call from the JNI stubs. */
void jvm_throw_new(struct jvm *jvm, const char *class_name, const char *msg);
/* The calling thread's pending exception, cleared as it is taken.  False when
 * nothing is pending.  `cls` is its slash-separated class name. */
bool jvm_take_pending_exception(struct jvm *jvm, jthrowable *object,
                                char *cls, size_t cls_cap,
                                char *msg, size_t msg_cap);

/* Internal Java string transfer. Both VMs use WTF-8 with an explicit byte
 * length; JNI modified UTF-8 is converted only at the native API boundary. */
jstring jvm_new_string_wtf8(struct jvm *jvm, const char *text, size_t bytes);
const char *jvm_string_wtf8(struct jvm *jvm, jstring string, size_t *bytes);
bool jvm_init_string_wtf8(struct jvm *jvm, jobject object, const char *text, size_t bytes);

const char*
jvm_get_class_name(struct jvm *jvm, jobject object);

/* Binary name of the class a Class object describes, or NULL if `object` is
 * not a Class.  Distinct from GetObjectClass(instance) → class name. */
const char *
jvm_described_class_name(struct jvm *jvm, jobject object);

/* Internal Class transfer: primitive Class objects have descriptors but are
 * not loadable through JNI FindClass or Java Class.forName. */
jclass jvm_primitive_class(struct jvm *jvm, const char *descriptor);

/* Whether the stub layer actually implements `method` — i.e. whether a stub
 * symbol resolves for it, here or on one of its superclasses.  Without this a
 * caller cannot tell a stub that legitimately returned 0/null from a method
 * that was never implemented: both come back as zero, and the second is the
 * silent failure this emulator keeps having to hunt down. */
bool
jvm_method_has_stub(JNIEnv *env, jmethodID method);

/* Declaring class, name and descriptor behind a jfieldID.  A field id is a
 * method object here; this is how a caller outside jvm.c can read it. */
bool
jvm_field_info(struct jvm *jvm, jfieldID field, const char **klass,
               const char **name, const char **type);

void*
jvm_get_native_method(struct jvm *jvm, const char *klass, const char *method);

void
jvm_release(struct jvm *jvm);

/* Drop a JNI local created solely for a Java-to-native bridge call.  The
 * bridge clears its DVM mapping first.  A global reference keeps the handle
 * alive; otherwise even an opaque instance can be reclaimed. */
void jvm_mark_bridge_local(struct jvm *jvm, jobject object);
jobject jvm_resolve_reference(struct jvm *jvm, jobject object);
bool jvm_is_weak_reference(struct jvm *jvm, jobject object);
void *jvm_native_frame_begin(struct jvm *jvm);
jobject jvm_native_frame_end(struct jvm *jvm, void *frame, jobject result);
bool jvm_release_bridge_local(struct jvm *jvm, jobject object);
int jvm_bridge_ref_count(struct jvm *jvm, jobject object);
/* Weak global references that still resolve to this handle's object. */
int jvm_weak_ref_count(struct jvm *jvm, jobject object);
uint32_t jvm_handle_epoch(struct jvm *jvm, jobject object);
/* Consume the bridge's own local reference; false if native code already deleted it. */
bool jvm_bridge_take_pending(struct jvm *jvm, jobject object);

void
jvm_init(struct jvm *jvm);

/* For static storage, either fresh or reset by jvm_release(). */
void jvm_init_zeroed(struct jvm *jvm);

/* Immutable Android MotionEvent payload.  Each injected touch gets its own
 * JVM_OBJECT_MOTION instance; getters read only that object, never global
 * state — Unity keeps the jobject and reads it again during PlayerLoop. */
typedef luna_touch_event lunaria_touch_event;

jobject
jvm_new_motion_event(struct jvm *jvm, const lunaria_touch_event *ev);

/* Copy payload out of a JVM_OBJECT_MOTION handle.  Returns false for other types. */
bool
jvm_motion_event_read(struct jvm *jvm, jobject object, lunaria_touch_event *out);

struct jvm*
jnienv_get_jvm(JNIEnv *env);

/* Per-File path storage (java/io/File). jobject handles index this table. */
void jni_file_set_path(jobject file, const char *path);
jobject jni_context_get_dir(JNIEnv *env, jstring name, jint mode);
const char *jni_file_get_path(jobject file);
void jni_set_current_activity(JNIEnv *env, jobject activity);
/* Host framework caches own strong JNI globals; every outward result is a
 * fresh local. Slots are cleared when this JVM is released. */
jobject jvm_cached_object(JNIEnv *env, jobject *slot, const char *class_name);
jobject jvm_cached_object_init(JNIEnv *env, jobject *slot, const char *class_name,
                               void (*initialize)(JNIEnv *, jobject, void *), void *data);
bool jvm_cache_reference(JNIEnv *env, jobject *slot, jobject value);
jobject jni_get_current_activity(void);
void jni_file_bind_ctor(JNIEnv *env, jobject file, jmethodID ctor, va_list ap);
void jni_file_bind_ctor_a(JNIEnv *env, jobject file, jmethodID ctor, const jvalue *args);

/* Diagnostics for the JNI stub-resolution cache (see jvm::wrap_cache). */
void jvm_wrap_stats(unsigned long long *resolves, unsigned long long *ns,
                    unsigned long long *hits);

/* Android log policy shared by JNI and dex callers. */
bool lunaria_log_is_loggable(const char *tag, int priority,
                             const char *(*property)(const char *));

/* logd's main buffer.  Every android.util.Log call lands here as well as on
 * stderr, so `logcat -d` -- which crash reporters run and attach -- has the
 * app's own log to dump.  Lines are kept in logcat's threadtime format. */
void lunaria_logbuf_write(char priority,const char *tag,const char *message);
/* The newest lines that fit in `capacity`-1 bytes, oldest first, whole lines
 * only; NUL-terminated.  Returns the length. */
size_t lunaria_logbuf_read(char *out,size_t capacity);
void lunaria_logbuf_clear(void);

/* Process Application bootstrap: constructor, attachment, providers, onCreate. */
int luna_application_start(struct jvm *jvm,const char *manifest_class,
                           bool (*in_dex)(const char *),int (*providers)(struct jvm *,jobject),
                           jobject *base_out,jobject *application_out);

/* Manifest provider installation plan, shared by loader and PackageManager. */
struct luna_provider {
  char *name, *authority, *metadata, *process;
  int enabled, init_order, grant_uri, multiprocess;
  size_t ordinal;
};
struct luna_providers {
  char *storage;
  struct luna_provider *items;
  size_t count;
};
void luna_providers_close(struct luna_providers *);
int luna_providers_open(struct luna_providers *,const char *text,const char *package);
int luna_provider_local(const struct luna_provider *,const char *process);
int luna_provider_authority(const struct luna_provider *,const char *authority);

/* Caller may hold the interpreter lock; these only take the JVM metadata lock. */
size_t jvm_live_objects(struct jvm *jvm,uint64_t *allocations);
/* Hold reference mutations across the complete managed mark/sweep: a weak
 * promotion must not introduce a new root between tracing and reclamation. */
void jvm_binding_collection_begin(void);
void jvm_binding_collection_end(void);

/* Atomically release a bridge global only if no native strong reference remains. */
void jvm_report_live_classes(struct jvm *jvm);
void jvm_mark_reclaimable(struct jvm *jvm, jobject object);
bool jvm_release_unreachable_binding(struct jvm *jvm,jobject object,bool managed_instance);

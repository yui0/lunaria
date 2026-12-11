/*
 * Copyright © 2026 Yuichiro Nakada / Project Lunaria
 *
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/.
 */

/*
 * JNI native method stubs for Android/Java/Unity APIs (merged from libjvm-*.c).
 */

#include <ctype.h>
#include <assert.h>
#include "lunaria_os.h"

#include <libgen.h>
#include <pthread.h>
#include <limits.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include "jvm/jni.h"
#include "jvm.h"
#include "arm_exec.h"
#include "dvm/dvm.h"

extern void arm_exec_drain_gl_thread_jobs(void);
const char *arm_exec_get_main_lib_dir(void);

#define JNI_FILE_PATHS_MAX 65536u
static char *g_file_paths[JNI_FILE_PATHS_MAX];
static jobject g_current_activity;

void
jni_set_current_activity(JNIEnv *env, jobject activity)
{
  if (!jvm_cache_reference(env, &g_current_activity, activity)) return;
  /* IronSource (and many other Unity plugins) read the public static field
   * UnityPlayer.currentActivity via sget, not the currentActivity() accessor
   * stub.  Mirror the process Activity into that field whenever it is set,
   * the same way UnityPlayer itself does after attach. */
  if (env && activity)
    dvm_jni_bind_unity_activity(env, activity);
}

jobject
jni_get_current_activity(void)
{
  return g_current_activity;
}

void
jni_file_set_path(jobject file, const char *path)
{
  if (!file)
    return;
  uintptr_t idx = (uintptr_t)file;
  if (idx >= JNI_FILE_PATHS_MAX)
    return;
  char *copy=path ? luna_java_file_normalize(path) : NULL;
  if(path && !copy)return;
  free(g_file_paths[idx]);
  g_file_paths[idx]=copy;
}

const char *
jni_file_get_path(jobject file)
{
  if (!file)
    return NULL;
  uintptr_t idx = (uintptr_t)file;
  return (idx < JNI_FILE_PATHS_MAX) ? g_file_paths[idx] : NULL;
}

static jstring
jni_file_path_string(JNIEnv *env,jobject object)
{
  const char *path=jni_file_get_path(object);
  return (*env)->NewStringUTF(env,path ? path : "");
}

void
jni_file_bind_ctor_a(JNIEnv *env,jobject file,jmethodID ctor,const jvalue *args)
{
  struct jvm *jvm=jnienv_get_jvm(env);
  if(!jvm || !file || !ctor || !args)return;
  struct jvm_object *method=&jvm->objects[(uintptr_t)ctor-1];
  if(method->type!=JVM_OBJECT_METHOD || !method->method.signature.data)return;
  const char *sig=method->method.signature.data;
  bool single=!strcmp(sig,"(Ljava/lang/String;)V");
  bool parent_file=!strcmp(sig,"(Ljava/io/File;Ljava/lang/String;)V");
  if(!single && !parent_file && strcmp(sig,"(Ljava/lang/String;Ljava/lang/String;)V"))return;
  jstring child=(jstring)args[single ? 0 : 1].l;
  if(!child) {
    jclass exception=(*env)->FindClass(env,"java/lang/NullPointerException");
    (*env)->ThrowNew(env,exception,"pathname");
    return;
  }
  const char *tail=(*env)->GetStringUTFChars(env,child,NULL);
  jstring parent_string=!single && !parent_file ? (jstring)args[0].l : NULL;
  const char *parent=single ? NULL : parent_file ? jni_file_get_path((jobject)args[0].l) :
                     parent_string ? (*env)->GetStringUTFChars(env,parent_string,NULL) : NULL;
  char *path=single ? luna_java_file_normalize(tail) : luna_java_file_resolve(!parent_file && parent && !*parent ? NULL : parent,tail);
  if(path) {
    jni_file_set_path(file,path);
    free(path);
  }
  else {
    jclass exception=(*env)->FindClass(env,"java/lang/OutOfMemoryError");
    (*env)->ThrowNew(env,exception,"pathname");
  }
  if(parent_string && parent)(*env)->ReleaseStringUTFChars(env,parent_string,parent);
  if(tail)(*env)->ReleaseStringUTFChars(env,child,tail);
}

void
jni_file_bind_ctor(JNIEnv *env,jobject file,jmethodID ctor,va_list ap)
{
  struct jvm *jvm=jnienv_get_jvm(env);
  if(!jvm || !file || !ctor)return;
  struct jvm_object *method=&jvm->objects[(uintptr_t)ctor-1];
  if(method->type!=JVM_OBJECT_METHOD || !method->method.signature.data)return;
  const char *sig=method->method.signature.data;
  jvalue values[2]= {{0}};
  if(!strcmp(sig,"(Ljava/lang/String;)V"))values[0].l=va_arg(ap,jobject);
  else if(!strcmp(sig,"(Ljava/io/File;Ljava/lang/String;)V") ||
          !strcmp(sig,"(Ljava/lang/String;Ljava/lang/String;)V")) {
    values[0].l=va_arg(ap,jobject);
    values[1].l=va_arg(ap,jobject);
  } else return;
  jni_file_bind_ctor_a(env,file,ctor,values);
}

/* Forward declaration — implemented in arm_exec.cpp */

void
java_lang_System_load(JNIEnv *env, jobject object, va_list args)
{
  assert(env && object);
  if (!JVM_VA_HAS_ARGS(args)) return;
  jstring jlib = va_arg(args, jstring);
  const char *lib = (*env)->GetStringUTFChars(env, jlib, NULL);
  if (!lib) return;

  /* Absolute path into the guest ELF loader.  Host/apkenv dlopen rejects
   * aarch64 APS2 objects the arm64 loader already unpacks. */
  if (arm_exec_system_load(lib) < 0)
    fprintf(stderr, "java/lang/System/load: failed to load `%s`\n", lib);

  (*env)->ReleaseStringUTFChars(env, jlib, lib);
}

jobject
java_lang_ClassLoader_findLibrary(JNIEnv *env, jobject object, va_list args)
{
  assert(env && object);
  if (!JVM_VA_HAS_ARGS(args)) return NULL;
  jvalue argument = { .l = va_arg(args, jstring) }, result = {0};
  if (dvm_jni_invoke(env, "java/lang/ClassLoader", "findLibrary",
                     "(Ljava/lang/String;)Ljava/lang/String;", object, false,
                     NULL, &argument, &result))
    return result.l;
  const char *libname = (*env)->GetStringUTFChars(env, argument.l, NULL);
  const char *libdir = arm_exec_get_main_lib_dir();
  char lib[4096];
  lib[0] = '\0';
  if (!libname || !*libname)
    return NULL;
  /* Full path: as-is, then +.so (mono probes without the suffix first). */
  if (strchr(libname, '/')) {
    if (access(libname, F_OK) == 0)
      snprintf(lib, sizeof(lib), "%s", libname);
    else {
      size_t n = strlen(libname);
      if (n + 4 < sizeof(lib) && (n < 3 || strcmp(libname + n - 3, ".so") != 0)) {
        snprintf(lib, sizeof(lib), "%s.so", libname);
        if (access(lib, F_OK) != 0) lib[0] = '\0';
      }
    }
  } else {
    /* Bare name: try Android spellings under the APK lib dir. */
    size_t nl = strlen(libname);
    int has_so = nl > 3 && !strcmp(libname + nl - 3, ".so");
    int has_lib = nl > 3 && !strncmp(libname, "lib", 3);
    char cand[4096];
    int i, ntry = 0;
    const char *cands[4];
    if (libdir && *libdir) {
      if (has_so) {
        snprintf(cand, sizeof(cand), "%s/%s", libdir, libname);
        cands[ntry++] = cand;
      } else if (has_lib) {
        static char a[4096], b[4096];
        snprintf(a, sizeof(a), "%s/%s.so", libdir, libname);
        snprintf(b, sizeof(b), "%s/%s", libdir, libname);
        cands[ntry++] = a;
        cands[ntry++] = b;
      } else {
        static char a[4096], b[4096], c[4096], d[4096];
        snprintf(a, sizeof(a), "%s/lib%s.so", libdir, libname);
        snprintf(b, sizeof(b), "%s/%s.so", libdir, libname);
        snprintf(c, sizeof(c), "%s/lib%s", libdir, libname);
        snprintf(d, sizeof(d), "%s/%s", libdir, libname);
        cands[ntry++] = a;
        cands[ntry++] = b;
        cands[ntry++] = c;
        cands[ntry++] = d;
      }
    } else if (has_so) {
      cands[ntry++] = libname;
    } else if (has_lib) {
      snprintf(cand, sizeof(cand), "%s.so", libname);
      cands[ntry++] = cand;
    } else {
      snprintf(cand, sizeof(cand), "lib%s.so", libname);
      cands[ntry++] = cand;
    }
    for (i = 0; i < ntry; ++i) {
      if (access(cands[i], F_OK) == 0) {
        snprintf(lib, sizeof(lib), "%s", cands[i]);
        break;
      }
    }
  }
  if (!lib[0]) return NULL;
  return (*env)->NewStringUTF(env, lib);
}

jobject
java_lang_ClassLoader_findClass(JNIEnv *env, jobject object, va_list args)
{
  assert(env && object);
  if (!JVM_VA_HAS_ARGS(args)) return NULL;
  jstring str = va_arg(args, jstring);
  const char *utf = (*env)->GetStringUTFChars(env, str, NULL);
  return (*env)->FindClass(env, utf);
}

/* ClassLoader.loadClass(name) — same as findClass for our stub JVM.
 * libgpg's DexClassLoader.loadClass must not fall through to a NULL wrapper
 * call (host SIGSEGV); map the name onto FindClass so GMS class handles exist. */
jobject
java_lang_ClassLoader_loadClass(JNIEnv *env, jobject object, va_list args)
{
  return java_lang_ClassLoader_findClass(env, object, args);
}

jobject
dalvik_system_DexClassLoader_loadClass(JNIEnv *env, jobject object, va_list args)
{
  return java_lang_ClassLoader_findClass(env, object, args);
}

jobject
dalvik_system_BaseDexClassLoader_loadClass(JNIEnv *env, jobject object, va_list args)
{
  return java_lang_ClassLoader_findClass(env, object, args);
}

jobject
java_lang_Class_getClassLoader(JNIEnv *env, jobject object)
{
  assert(env && object);
  return dvm_jni_get_class_loader(env, object);
}

jclass
java_lang_Class_forName(JNIEnv *env, jobject object, va_list args)
{
  assert(env && object);
  if (!JVM_VA_HAS_ARGS(args)) return NULL;
  jstring str = va_arg(args, jstring);
  const char *utf = (*env)->GetStringUTFChars(env, str, NULL);
  return (*env)->FindClass(env, utf);
}

jstring
java_lang_Class_getName(JNIEnv *env, jobject object)
{
  assert(env && object);

  {
    struct {
      union {
        void *ptr;
        struct jvm* (*fun)(JNIEnv*);
      } jnienv_get_jvm;

      union {
        void *ptr;
        const char* (*fun)(const struct jvm*, jobject);
      } jvm_get_class_name;
    } jvm;

    if ((jvm.jnienv_get_jvm.ptr = luna_os_library_symbol(NULL, "jnienv_get_jvm")) && (jvm.jvm_get_class_name.ptr = luna_os_library_symbol(NULL, "jvm_get_class_name"))) {
      struct jvm *jvm_ = jvm.jnienv_get_jvm.fun(env);
      const char *name = jvm.jvm_get_class_name.fun(jvm_, object);
      const char *primitive = luna_java_primitive_name(name);
      return (*env)->NewStringUTF(env, primitive ? primitive : name);
    }
  }

  fprintf(stderr, "%s: returning NULL, as running in unknown JVM and don't know how to get class name\n", __func__);
  return NULL;
}

jclass
java_lang_Object_getClass(JNIEnv *env, jobject object)
{
  assert(env && object);
  return (*env)->GetObjectClass(env, object);
}

jstring
java_io_File_getPath(JNIEnv *env, jobject object, va_list args)
{
  assert(env && object);
  (void)args;
  return jni_file_path_string(env, object);
}

jstring
java_io_File_getParent(JNIEnv *env, jobject object, va_list args)
{
  assert(env && object);
  (void)args;
  const char *p=jni_file_get_path(object);
  const char *slash=p ? strrchr(p,'/') : NULL;
  if(!slash || !strcmp(p,"/"))return NULL;
  char *parent=luna_strndup(p,slash==p ? 1 : (size_t)(slash-p));
  jstring result=parent ? (*env)->NewStringUTF(env,parent) : NULL;
  free(parent);
  return result;
}

jboolean
java_lang_String_equals(JNIEnv *env, jobject object, va_list args)
{
  assert(env && object);
  if (!JVM_VA_HAS_ARGS(args)) return false;
  jstring str = va_arg(args, jstring);
  const char *utf1 = (*env)->GetStringUTFChars(env, object, NULL);
  const char *utf2 = (*env)->GetStringUTFChars(env, str, NULL);
  const jboolean equal = (utf1 == utf2 || (utf1 && utf2 && !strcmp(utf1, utf2)));
  (*env)->ReleaseStringUTFChars(env, object, utf1);
  (*env)->ReleaseStringUTFChars(env, str, utf2);
  return equal;
}

/* Locale methods use the VM implementation so Java and JNI observe the
 * same default, explicit Locale instances and Locale.setDefault changes. */
static jobject runtime_default_locale(JNIEnv *env)
{
  jclass cls=(*env)->FindClass(env,"java/util/Locale");
  jmethodID method=cls ? (*env)->GetStaticMethodID(env,cls,"getDefault","()Ljava/util/Locale;") : NULL;
  jobject result=method ? (*env)->CallStaticObjectMethod(env,cls,method) : NULL;
  if (cls) (*env)->DeleteLocalRef(env,cls);
  return result;
}

/* Choreographer.getInstance() → singleton stub.  UnityChoreographer's init
 * message (what=0) stores a GlobalRef of this at [this+0x70] and the main
 * thread waits on cond this+0xc until it is non-NULL — returning NULL here
 * deadlocks startup. */
jobject
android_view_Choreographer_getInstance(JNIEnv *env, jclass clazz)
{
  assert(env);
  static jobject sv;
  return jvm_cached_object(env, &sv, "android/view/Choreographer");
}

/* Scanner.useDelimiter(pattern) → the Scanner itself (fluent API).  Unity reads
 * small text resources via `new Scanner(stream).useDelimiter("\\A").next()`.
 * Returning NULL left the guest calling next() on a null Scanner → vtable load
 * through garbage → wild jump.  Returning `object` keeps the chain on a valid
 * handle; the subsequent hasNext()/next() can then resolve cleanly. */
jobject
java_util_Scanner_useDelimiter(JNIEnv *env, jobject object, va_list args)
{
  assert(env && object);
  (void)args;
  return object;
}

/* Scanner.hasNext() / Scanner.hasNextLine() → false: the scanner stub has no
 * backing stream, so no further tokens exist. */
jboolean
java_util_Scanner_hasNext(JNIEnv *env, jobject object)
{
  assert(env && object);
  return 0;
}

jboolean
java_util_Scanner_hasNextLine(JNIEnv *env, jobject object)
{
  assert(env && object);
  return 0;
}

/* Scanner.next() / Scanner.nextLine(): Unity calls this after
 * new Scanner(stream).useDelimiter("\\A").next() to read a whole resource
 * file as a string.  With our stub Scanner there is no backing stream, so
 * return an empty string (the safe value for missing/empty resources). */
jstring
java_util_Scanner_next(JNIEnv *env, jobject object)
{
  assert(env && object);
  return (*env)->NewStringUTF(env, "");
}

jstring
java_util_Scanner_nextLine(JNIEnv *env, jobject object)
{
  assert(env && object);
  return (*env)->NewStringUTF(env, "");
}

/* Scanner.close() — no-op: the stub has no resources to release. */
void
java_util_Scanner_close(JNIEnv *env, jobject object)
{
  (void)env;
  (void)object;
}

/* Object.toString and subclass overrides are owned by the VM. A native
 * fallback here would hide Locale.toString and every other VM override. */

/* Collections are owned by the DVM runtime. JNI calls must reach its Map,
 * Set and Iterator methods so native writes and bytecode reads share state. */

/* ------------------------------------------------------------------------ *
 * android.util.Log
 *
 * Every Android app logs through this class, and the SDKs a title bundles
 * (Netmarble, AppsFlyer, CrashSight, Epic's own GameActivity) narrate what they
 * are doing there and nowhere else.  With no implementation the calls returned
 * 0 and the text was dropped on the floor, so the Java half of a run was mute.
 * The platform writes to logcat; here stderr is the log, next to the emulator's
 * own trace.
 * ------------------------------------------------------------------------ */

static jint
android_log_write(JNIEnv *env, char level, va_list args)
{
  if (!JVM_VA_HAS_ARGS(args)) return 0;
  const char *tag = (*env)->GetStringUTFChars(env, va_arg(args, jstring), NULL);
  /* Log.w(String, Throwable) has no message argument; GetStringUTFChars
   * answers NULL for a non-string handle rather than misreading it. */
  const char *msg = (*env)->GetStringUTFChars(env, va_arg(args, jstring), NULL);
  fprintf(stderr, "[java %c/%s] %s\n", level, tag ? tag : "?", msg ? msg : "");
  lunaria_logbuf_write(level, tag, msg);
  return (jint)((tag ? strlen(tag) : 0) + (msg ? strlen(msg) : 0) + 2);
}

jint android_util_Log_v(JNIEnv *env, jobject o, va_list a)
{
  (void)o;
  return android_log_write(env, 'V', a);
}
jint android_util_Log_d(JNIEnv *env, jobject o, va_list a)
{
  (void)o;
  return android_log_write(env, 'D', a);
}
jint android_util_Log_i(JNIEnv *env, jobject o, va_list a)
{
  (void)o;
  return android_log_write(env, 'I', a);
}
jint android_util_Log_w(JNIEnv *env, jobject o, va_list a)
{
  (void)o;
  return android_log_write(env, 'W', a);
}
jint android_util_Log_e(JNIEnv *env, jobject o, va_list a)
{
  (void)o;
  return android_log_write(env, 'E', a);
}
jint android_util_Log_wtf(JNIEnv *env, jobject o, va_list a)
{
  (void)o;
  return android_log_write(env, 'F', a);
}

/* println(int priority, String tag, String msg): the priority comes first. */
jint
android_util_Log_println(JNIEnv *env, jobject object, va_list args)
{
  (void)object;
  if (!JVM_VA_HAS_ARGS(args)) return 0;
  int prio = va_arg(args, jint);
  static const char lv[] = "??VDIWEF";
  return android_log_write(env, lv[(prio >= 2 && prio <= 7) ? prio : 0], args);
}

/* isLoggable is an application-side guard, with Android's INFO default. */
jboolean
android_util_Log_isLoggable(JNIEnv *env, jobject object, va_list args)
{
  (void)object;
  jstring string=va_arg(args,jstring);
  int priority=va_arg(args,jint);
  const char *tag=string ? (*env)->GetStringUTFChars(env,string,NULL) : NULL;
  bool result=lunaria_log_is_loggable(tag,priority,lunaria_android_property);
  if(tag) (*env)->ReleaseStringUTFChars(env,string,tag);
  return result ? JNI_TRUE : JNI_FALSE;
}

jstring
android_util_Log_getStackTraceString(JNIEnv *env, jobject object, va_list args)
{
  (void)object;
  (void)args;
  return (*env)->NewStringUTF(env, "");
}

/* ------------------------------------------------------------------------ *
 * android.opengl.GLESxx.glGetString
 *
 * Epic's ElectraTextureSample picks its bitmap-renderer path by reading
 * GL_VERSION from Java and calling String.contains() on it.  Without this the
 * call returned null and Initialize() died in the constructor with an NPE, so
 * video playback never came up at all.  The answer comes from the host GL,
 * cached while a context was current — the Java caller runs on the game thread,
 * which has none.
 * ------------------------------------------------------------------------ */

static jstring
android_gl_get_string(JNIEnv *env, va_list args)
{
  if (!JVM_VA_HAS_ARGS(args)) return NULL;
  unsigned name = (unsigned)va_arg(args, jint);
  const char *s = arm_exec_gl_string(name);
  return s ? (*env)->NewStringUTF(env, s) : NULL;
}

jstring android_opengl_GLES10_glGetString(JNIEnv *env, jobject o, va_list a)
{
  (void)o;
  return android_gl_get_string(env, a);
}
jstring android_opengl_GLES20_glGetString(JNIEnv *env, jobject o, va_list a)
{
  (void)o;
  return android_gl_get_string(env, a);
}
jstring android_opengl_GLES30_glGetString(JNIEnv *env, jobject o, va_list a)
{
  (void)o;
  return android_gl_get_string(env, a);
}
jstring android_opengl_GLES31_glGetString(JNIEnv *env, jobject o, va_list a)
{
  (void)o;
  return android_gl_get_string(env, a);
}
jstring android_opengl_GLES32_glGetString(JNIEnv *env, jobject o, va_list a)
{
  (void)o;
  return android_gl_get_string(env, a);
}


/* ---------------------------------------------------------------------------
 * The device this emulator reports itself as.  See struct lunaria_device.
 *
 * Every profile below is a machine that shipped: the board, the SoC, the build
 * id, the incremental and the security patch are the ones that device really
 * carried at that platform level, so the fingerprint assembled from them is a
 * string that existed.  Add one by copying the values out of a real device's
 * `getprop`; do not invent them, because the whole point of the table is that
 * each row describes something that was built.
 * ------------------------------------------------------------------------ */
static const struct lunaria_device k_devices[] = {
  { "pixel6", "Google", "google", "Pixel 6", "oriole", "oriole", "oriole",
    "gs101", "oriole", "SQ3A.220705.003.A1", "8672226", "2022-07-05",
    "Bosch", "LSM6DSO Accelerometer", "LSM6DSO Gyroscope", 31,
    1080, 2400, 420
  },
  { "pixel7", "Google", "google", "Pixel 7", "panther", "panther", "panther",
    "gs201", "panther", "TQ3A.230805.001", "10316531", "2023-08-05",
    "Bosch", "BMI323 Accelerometer", "BMI323 Gyroscope", 33,
    1080, 2400, 420
  },
  { "galaxys21", "samsung", "samsung", "SM-G991B", "o1sxxx", "o1s", "exynos2100",
    "exynos2100", "exynos2100", "SP1A.210812.016", "G991BXXU4CVF2",
    "2022-06-01", "STMicroelectronics", "LSM6DSO Accelerometer",
    "LSM6DSO Gyroscope", 31,
    1080, 2400, 420
  },
  /* The emulator's own former identity.  Kept so the previous behaviour is
   * still reachable, and because it is the honest answer when the point is
   * to say "this is Lunaria" rather than to imitate a phone.  It names no
   * device that exists, which is exactly why it is not the default. */
  { "lunaria", "Lunaria", "Lunaria", "Lunaria", "lunaria", "lunaria",
    "lunaria", "lunaria", "lunaria", NULL, "1", "2026-09-05",
    "Lunaria", "Lunaria Accelerometer", "Lunaria Gyroscope", 31,
    720, 1280, 320
  },
  /* Moto G6 Play: a 720x1440 phone that shipped in volume and is squarely
   * inside every mobile title's supported set.  Kept as the real-device
   * low-resolution answer for a run that has to look like a phone. */
  { "motog6play", "motorola", "motorola", "moto g(6) play", "aljeter",
    "aljeter", "msm8937", "msm8937", "qcom", "OPP28.85-13", "13",
    "2018-08-01", "STMicroelectronics", "LSM6DSM Accelerometer",
    "LSM6DSM Gyroscope", 27,
    720, 1440, 320
  },
  /* The default.  A Pixel 6 Pro (raven, same gs101 / Mali-G78 as the Pixel 6;
   * Android 13 build matching /data/adb/pif.json) in every respect an engine can match on --
   * make, brand, model, device, board, platform, hardware -- with a
   * 1024x576 landscape panel, which is the surface this emulator actually
   * presents on a desktop.
   *
   * The identity has to be a real device, and it has to be *this* one.
   * Android engines pick their per-device settings by matching those
   * fields: UE4's [AndroidDeviceProfileMatchingRules] compares DeviceMake,
   * DeviceModel and GpuFamily, and a name no rule mentions falls through to
   * the bare [Android DeviceProfile], where sg.ResolutionQuality is unset.
   * Cross Worlds then clamps to UE's 10% floor and draws its world into a
   * 103x58 buffer stretched over the window -- measured with
   * LUNARIA_DRAW_CENSUS on 2026-09-19 against efed3fe, which reported a
   * Pixel 6 and got a full-size 1024x576 scene.  Pixel 6 specifically
   * because guest_gl_identity_string() already answers ARM / Mali-G78, and
   * that is the Pixel 6's GPU: a process may not be one device to
   * glGetString and another to Build.
   *
   * The panel is the one field that is *not* the Pixel 6's, and that is the
   * honest way round.  lunaria_screen() hands the guest this panel at 1:1,
   * so DisplayMetrics, Display.getRealSize() and AConfiguration all report
   * the surface the app is really given -- which is what an app is entitled
   * to assume, and what a scaled-down window used to break. */
  { "desktop", "Google", "google", "Pixel 6 Pro", "raven", "raven", "raven",
    "gs101", "raven", "TQ3A.230901.001", "10750268", "2023-09-01",
    "Bosch", "LSM6DSO Accelerometer", "LSM6DSO Gyroscope", 33,
    576, 1024, 320
  },
  /* The same Pixel 6 Pro with its own 1440x3120 / 512 dpi panel. */
  { "pixel6pro", "Google", "google", "Pixel 6 Pro", "raven", "raven", "raven",
    "gs101", "raven", "TQ3A.230901.001", "10750268", "2023-09-01",
    "Bosch", "LSM6DSO Accelerometer", "LSM6DSO Gyroscope", 33,
    1440, 3120, 512
  },
};

static const struct lunaria_device *const k_device_list[] = {
  &k_devices[0], &k_devices[1], &k_devices[2], &k_devices[3], &k_devices[4],
  &k_devices[5], &k_devices[6], NULL
};

const struct lunaria_device *const *
lunaria_device_list(void)
{
  return k_device_list;
}

static const char *
device_env(const char *suffix, const char *fallback)
{
  char var[64];
  snprintf(var, sizeof var, "LUNARIA_DEVICE_%s", suffix);
  const char *v = getenv(var);
  return (v && *v) ? v : fallback;
}

const struct lunaria_device *
lunaria_device(void)
{
  static struct lunaria_device active;
  static int resolved;
  if (resolved) return &active;
  resolved = 1;

  /* The "desktop" profile, for the reason given at its table entry. */
  const struct lunaria_device *base = &k_devices[5];
  const char *want = getenv("LUNARIA_DEVICE");
  if (want && *want) {
    const struct lunaria_device *hit = NULL;
    for (size_t i = 0; i < sizeof k_devices / sizeof k_devices[0]; ++i)
      if (!strcasecmp(want, k_devices[i].key)) {
        hit = &k_devices[i];
        break;
      }
    if (hit) {
      base = hit;
    } else {
      fprintf(stderr, "[jvm] LUNARIA_DEVICE=%s is not a known profile; "
                      "using %s.  Known:", want, base->key);
      for (size_t i = 0; i < sizeof k_devices / sizeof k_devices[0]; ++i)
        fprintf(stderr, " %s", k_devices[i].key);
      fputc('\n', stderr);
    }
  }
  active = *base;
  active.manufacturer   = device_env("MANUFACTURER", base->manufacturer);
  active.brand          = device_env("BRAND", base->brand);
  active.model          = device_env("MODEL", base->model);
  active.name           = device_env("NAME", base->name);
  active.device         = device_env("DEVICE", base->device);
  active.board          = device_env("BOARD", base->board);
  active.platform       = device_env("PLATFORM", base->platform);
  active.hardware       = device_env("HARDWARE", base->hardware);
  active.build_id       = device_env("BUILD_ID", base->build_id);
  active.incremental    = device_env("INCREMENTAL", base->incremental);
  active.security_patch = device_env("SECURITY_PATCH", base->security_patch);
  if (want && *want)
    fprintf(stderr, "[jvm] device: %s %s (%s, %s, API %d)\n",
            active.manufacturer, active.model, active.device,
            active.platform, active.sdk);
  return &active;
}

/* ---------------------------------------------------------------------------
 * The emulated display.
 *
 * The panel comes from the device profile, because that is what it is a
 * property of: a Pixel 6 has a 1080x2400 screen at 420 dpi whether or not the
 * title running on it has an opinion.  Two things then act on it, and both are
 * things a real device can do to itself:
 *
 *   - the app's android:screenOrientation decides which way up it is, exactly
 *     as the window manager would;
 *   - LUNARIA_SCALE shrinks it, pixels and density together, which is what
 *     `wm size` and `wm density` do.  Scaling only the pixels would leave the
 *     guest computing dp from a density its own pixel count contradicts, and
 *     every layout that sizes itself in dp would come out wrong.
 *
 * Defaulting the scale below 1 is a deliberate choice about the host window,
 * not about the device: a 2400x1080 window is larger than most desktops want
 * a phone drawn at, and the operator who does want the panel at its true size
 * asks for it (LUNARIA_SCALE=1).
 * ------------------------------------------------------------------------ */
#define LUNARIA_SCALE_DEFAULT 0.3

static long
screen_env_long(const char *name, long fallback)
{
  const char *v = getenv(name);
  if (!v || !*v) return fallback;
  char *end = NULL;
  long n = strtol(v, &end, 10);
  return (end && end != v) ? n : fallback;
}

/* android:screenOrientation, as the launcher read it out of the manifest.
 * The landscape constants are the four in ActivityInfo that name a landscape
 * rotation; everything else (portrait, unspecified, sensor, absent) leaves the
 * panel the way the hardware is built. */
static int
screen_is_landscape(void)
{
  const char *o = getenv("ANDROID_SCREEN_ORIENTATION");
  if (!o || !*o) return 0;
  int rotation = lunaria_orientation_rotation(strtol(o, NULL, 10));
  return rotation == 1 || rotation == 3;
}

const struct lunaria_screen *
lunaria_screen(void)
{
  static struct lunaria_screen s;
  static int resolved;
  if (resolved) return &s;
  resolved = 1;

  const struct lunaria_device *d = lunaria_device();
  const char *orientation = getenv("ANDROID_SCREEN_ORIENTATION");
  long requested = orientation && *orientation ? strtol(orientation, NULL, 10) : -1;
  s.rotation = lunaria_orientation_rotation(requested);
  const int operator_chose_panel =
    (getenv("LUNARIA_DEVICE_SCREEN_WIDTH")   && *getenv("LUNARIA_DEVICE_SCREEN_WIDTH")) ||
    (getenv("LUNARIA_DEVICE_SCREEN_HEIGHT")  && *getenv("LUNARIA_DEVICE_SCREEN_HEIGHT")) ||
    (getenv("LUNARIA_DEVICE_SCREEN_DENSITY") && *getenv("LUNARIA_DEVICE_SCREEN_DENSITY")) ||
    (getenv("LUNARIA_SCALE")                 && *getenv("LUNARIA_SCALE"));
  int w   = (int)screen_env_long("LUNARIA_DEVICE_SCREEN_WIDTH",   d->screen_w);
  int h   = (int)screen_env_long("LUNARIA_DEVICE_SCREEN_HEIGHT",  d->screen_h);
  int dpi = (int)screen_env_long("LUNARIA_DEVICE_SCREEN_DENSITY", d->density);
  if (w < 64 || w > 8192) w = 1080;
  if (h < 64 || h > 8192) h = 2400;
  if (dpi < 40 || dpi > 1200) dpi = 420;
  if (w > h) {
    int t = w;  /* the table is portrait-natural */
    w = h;
    h = t;
  }
  if (screen_is_landscape()) {
    int t = w;
    w = h;
    h = t;
  }

  double scale = LUNARIA_SCALE_DEFAULT;
  const char *sc = getenv("LUNARIA_SCALE");
  if (sc && *sc) {
    char *end = NULL;
    double v = strtod(sc, &end);
    if (end != sc && v >= 0.1 && v <= 4.0) scale = v;
    else fprintf(stderr, "[jvm] LUNARIA_SCALE=%s is not a factor between "
                           "0.1 and 4.0; using %.2f\n", sc, scale);
  }

  /* Even dimensions: a chroma-subsampled encoder and a half-resolution
   * render target both want the surface to halve without a remainder. */
  s.width   = ((int)(w * scale + 0.5) + 1) & ~1;
  s.height  = ((int)(h * scale + 0.5) + 1) & ~1;
  s.density = (int)(dpi * scale + 0.5);

  /* The panel, at 1:1.  The surface the emulator presents, DisplayMetrics,
   * Display.getRealSize() and AConfiguration all have to describe one
   * display, and the app is entitled to assume the pixels it is given are
   * the pixels it was told about.  A scaled-down desktop-friendly window
   * broke that: UE was told one height and handed another, and
   * UGameUserSettings::UpdateResolutionQuality() -- which computes
   *     MinResolutionScale = max(MinYFor3DView / ScreenHeight * 100, 10)
   * and then raises its saved ResolutionQuality (0) to it -- landed on the
   * 10% floor, so Cross Worlds drew its world into a 103x58 buffer and
   * stretched it over the window (measured with LUNARIA_DRAW_CENSUS,
   * 2026-09-18: exactly 10% of the surface at both 1024x576 and 1280x720).
   *
   * Which panel that is, is the device profile's business, not this
   * function's: the default profile is a real low-resolution phone for
   * exactly the reason a smaller frame is wanted (see k_devices).
   * LUNARIA_SCALE, LUNARIA_WIDTH/HEIGHT and LUNARIA_DEVICE_SCREEN_* still
   * name something else for an operator who wants it -- and an operator who
   * does gets the mismatch back, knowingly. */
  if (!operator_chose_panel) {
    const int landscape = screen_is_landscape();
    s.width   = landscape ? (d->screen_h) : (d->screen_w);
    s.height  = landscape ? (d->screen_w) : (d->screen_h);
    s.density = d->density;
  }

  /* Exact sizes, for an operator who wants one particular surface rather
   * than a fraction of the device's.  These name pixels only; the density
   * has its own setting, so that asking for a window size does not silently
   * restate what kind of screen this is. */
  long ew = screen_env_long("LUNARIA_WIDTH", 0);
  long eh = screen_env_long("LUNARIA_HEIGHT", 0);
  if (ew >= 64 && ew <= 8192) s.width  = (int)ew;
  if (eh >= 64 && eh <= 8192) s.height = (int)eh;
  long ed = screen_env_long("LUNARIA_DPI", 0);
  if (ed >= 40 && ed <= 1200) s.density = (int)ed;
  if (s.density < 40) s.density = 40;

  fprintf(stderr, "[jvm] screen: %dx%d @ %d dpi (%s %s panel %dx%d @ %d dpi, "
                  "%s, LUNARIA_SCALE=%s)\n",
          s.width, s.height, s.density, d->manufacturer, d->model,
          d->screen_w, d->screen_h, d->density,
          screen_is_landscape() ? "landscape" : "portrait",
          operator_chose_panel
          ? (sc && *sc ? sc : "default-on-override")
          : "unset→panel 1:1");
  return &s;
}

/* The single answer to "which Android is this?".  See jvm.h for why there is
 * exactly one. */
int
lunaria_sdk_int(void)
{
  static int cached;
  if (!cached) {
    const char *e = getenv("LUNARIA_SDK_INT");
    if (!e || !*e) e = getenv("LUNARIA_PROP_RO_BUILD_VERSION_SDK");
    long v = (e && *e) ? strtol(e, NULL, 10) : 0;
    /* Unset, the level is the one the chosen device actually shipped with,
     * so the build id and the fingerprint cannot describe a release that
     * device never ran. */
    if (v < 1 || v > 99) v = lunaria_device()->sdk;
    if (v < 1 || v > 99) v = LUNARIA_SDK_INT_DEFAULT;
    cached = (int)v;
    if (cached != LUNARIA_SDK_INT_DEFAULT)
      fprintf(stderr, "[jvm] Android API level %d (LUNARIA_SDK_INT)%s\n",
              cached,
              cached < LUNARIA_SDK_INT_FLOOR
              ? " — below the supported floor (API 31 / Android 12)" : "");
  }
  return cached;
}

static int
manifest_sdk(const char *name, int fallback)
{
  const char *s = getenv(name);
  char *end = NULL;
  long value = (s && *s) ? strtol(s, &end, 10) : 0;
  return value > 0 && value <= 99 && end && !*end ? (int)value : fallback;
}

int lunaria_app_min_sdk(void)
{
  return manifest_sdk("ANDROID_MIN_SDK", 1);
}

int lunaria_app_target_sdk(void)
{
  /* PackageParser defaults an omitted target to the manifest's minimum,
   * which itself defaults to API 1. The device API is independent. */
  return manifest_sdk("ANDROID_TARGET_SDK", lunaria_app_min_sdk());
}

/* See jvm.h: the device spelling of this install.  The installer segment
 * matches what the module list already reports for the app's libraries. */
static void android_install_token(const char *label, const char *pkg,
                                  char out[23])
{
  static const char alphabet[] =
    "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_";
  uint64_t h = UINT64_C(1469598103934665603);
  /* The install is named by its package and version, not by where this process
   * happens to keep a copy of the APK: every process of the package -- the
   * launched one and each component host -- sees one install directory, and
   * it stays the same from run to run, as PackageManager's does. */
  int32_t version_code = 0;
  const char *version_name = NULL;
  arm_exec_apk_version(&version_code, &version_name);
  char version[32];
  snprintf(version, sizeof version, "%d", (int)version_code);
  const char *parts[3] = { label, pkg, version };
  for (unsigned p = 0; p < 3; ++p)
    for (const unsigned char *s =
           (const unsigned char *)(parts[p] ? parts[p] : ""); *s; ++s) {
      h ^= *s;
      h *= UINT64_C(1099511628211);
    }
  /* PackageManagerService names the directory with 16 random bytes in URL-safe base64:
   * 22 characters before the "==" padding.  16 bytes are 128 bits and 22 characters carry
   * 132, so the last character holds only two bits and is one of A, Q, g, w. */
  for (unsigned i = 0; i < 22; ++i) {
    h ^= h >> 12;
    h ^= h << 25;
    h ^= h >> 27;
    h *= UINT64_C(2685821657736338717);
    out[i] = i == 21 ? "AQgw"[(h >> 8) & 3u] : alphabet[h & 63u];
  }
  out[22] = '\0';
}

const char *lunaria_android_apk_dir(void)
{
  static char dir[PATH_MAX];
  const char *pkg = getenv("ANDROID_PACKAGE_NAME");
  if (!dir[0]) {
    char installer[23], instance[23];
    pkg = (pkg && *pkg) ? pkg : "com.lunaria.app";
    android_install_token("installer", pkg, installer);
    android_install_token("instance", pkg, instance);
    snprintf(dir, sizeof dir, "/data/app/~~%s==/%s-%s==",
             installer, pkg, instance);
  }
  return dir;
}

const char *lunaria_android_apk_path(void)
{
  const char *system_source = getenv("ANDROID_SYSTEM_SOURCE_DIR");
  if (system_source && *system_source) return system_source;
  static char path[PATH_MAX];
  if (!path[0]) snprintf(path, sizeof path, "%s/base.apk", lunaria_android_apk_dir());
  return path;
}

/* The directory an installed package's libraries are copied to is named for the
 * ABI of the package's own process: lib/arm64 for a 64-bit app, lib/arm for a
 * 32-bit one, whatever the APK calls its folder (arm64-v8a, armeabi-v7a).  An
 * app that checks its own libraries reads them from this path and compares what
 * it finds with the process it runs in. */
static const char *native_lib_abi_dir(void)
{
  return arm_exec_guest_is_64bit() ? "arm64" : "arm";
}

const char *lunaria_android_native_lib_path(void)
{
  static char path[PATH_MAX];
  if (!path[0])
    snprintf(path, sizeof path, "%s/lib/%s", lunaria_android_apk_dir(), native_lib_abi_dir());
  return path;
}

const char *lunaria_android_data_path(void)
{
  static char path[PATH_MAX];
  const char *pkg = getenv("ANDROID_PACKAGE_NAME");
  if (!path[0])
    /* The primary user's data directory as PackageManager reports it.  /data/user/0 is
     * a link to /data/data, so files there resolve to the same place (the path mapper
     * binds both), but this is the spelling an app is told: dataDir, getFilesDir(). */
    snprintf(path, sizeof path, "/data/user/0/%s",
             (pkg && *pkg) ? pkg : "com.lunaria.app");
  return path;
}

/* The installed-package ledger -- lunaria_android_package_count/at/find and
 * lunaria_android_package_visible -- lives in packages.c.  It is a model of
 * the device rather than of the running app, so it is its own translation
 * unit and its own configuration file; see the comment at the top of it.
 */

/* Build.VERSION.RELEASE for that level.  Apps parse this string (an integer
 * major version is what every release since 4.4 actually reports), so it has
 * to agree with SDK_INT rather than being a fixed literal. */
const char *
lunaria_android_release(void)
{
  static const char *cached;
  if (cached) return cached;
  const char *e = getenv("LUNARIA_ANDROID_RELEASE");
  if (e && *e) return (cached = e);
  static const struct {
    int sdk;
    const char *release;
  } map[] = {
    { 27, "8.1" }, { 28, "9" },  { 29, "10" }, { 30, "11" }, { 31, "12" },
    { 32, "12" },  { 33, "13" }, { 34, "14" }, { 35, "15" }, { 36, "16" },
  };
  const int sdk = lunaria_sdk_int();
  for (size_t i = 0; i < sizeof map / sizeof map[0]; ++i)
    if (map[i].sdk == sdk) return (cached = map[i].release);
  /* Outside the table: report the level itself rather than a version that
   * contradicts it. */
  static char buf[16];
  snprintf(buf, sizeof buf, "%d", sdk);
  return (cached = buf);
}

/* The device's build properties — one table, because Android has one.
 *
 * android.os.Build is not an independent source of facts: every field of it
 * is literally SystemProperties.get() of the property named below, read once
 * in its <clinit>.  This emulator answered the two halves separately -- the
 * Build fields said "berry"/"berry_hw"/"berry000" from here, the property
 * reads said "Lunaria"/"lunaria"/"" from two further tables in dvm_runtime.c
 * and arm_exec.cpp -- so a guest that asked the same question both ways got
 * two different answers.  No device can do that, and code that compares the
 * two (an anti-tamper module does exactly that, and so does any library
 * sniffing for an emulator) is reading a real inconsistency, not a heuristic.
 *
 * The other half of the same defect was absence.  A property this table did
 * not name came back as the empty string, and an empty string is not a value
 * any of these have on any device: Build.FINGERPRINT came back null,
 * ro.build.tags came back "" where a retail build says "release-keys", and
 * ro.secure came back "" -- which every caller parses as 0, the value that
 * means an engineering build with root.  Reporting a coherent retail device
 * is what this emulator is for; leaving the field blank reports a broken one.
 *
 * Values that follow from the platform level come from the same two functions
 * that decide it, so the build string cannot drift from SDK_INT either. */
/* lunaria.conf can replace any property in the table below:
 * LUNARIA_PROP_<NAME>, NAME being the property name in capitals with every
 * '.' as '_' (ro.boot.verifiedbootstate -> LUNARIA_PROP_RO_BOOT_VERIFIEDBOOTSTATE).
 * A value set there wins over the profile and over anything derived from it. */
static const char *
property_override(const char *name)
{
  char var[160] = "LUNARIA_PROP_";
  size_t n = strlen(var);
  if (strlen(name) + n + 1 > sizeof var) return NULL;
  for (const char *c = name; *c; ++c)
    var[n++] = (*c == '.') ? '_' : (char)toupper((unsigned char)*c);
  var[n] = 0;
  const char *v = getenv(var);
  return v && *v ? v : NULL;
}

static const char *
android_property_entry(const char *name, size_t index)
{
  const struct lunaria_device *dev = lunaria_device();
  static char sdk[8], fingerprint[192], display[96], build_id[48], density[16];
  if (!sdk[0]) {
    snprintf(sdk, sizeof sdk, "%d", lunaria_sdk_int());
    snprintf(density, sizeof density, "%d", dev->density);
    /* A retail build id is the platform's own release tag; DISPLAY is that
     * id again, and the fingerprint is assembled from the same parts in the
     * order the platform documents.  Every one of them therefore follows
     * whatever the active device profile (and any override) finally says. */
    if (dev->build_id && *dev->build_id)
      snprintf(build_id, sizeof build_id, "%s", dev->build_id);
    else
      snprintf(build_id, sizeof build_id, "%s.%s.001",
               dev->device, lunaria_android_release());
    snprintf(display, sizeof display, "%s", build_id);
    snprintf(fingerprint, sizeof fingerprint,
             "%s/%s/%s:%s/%s/%s:user/release-keys",
             dev->brand, dev->name, dev->device,
             lunaria_android_release(), build_id, dev->incremental);
    /* The system / vendor / boot-image fingerprints are copies of this one,
     * so replacing it here keeps them in step. */
    const char *fp = property_override("ro.build.fingerprint");
    if (fp) snprintf(fingerprint, sizeof fingerprint, "%s", fp);
  }

  const struct {
    const char *name, *value;
  } fixed[] = {
    { "ro.sf.lcd_density", density },
    /* identity */
    { "ro.product.manufacturer",  dev->manufacturer },
    { "ro.product.brand",         dev->brand },
    { "ro.product.model",         dev->model },
    { "ro.product.name",          dev->name },
    { "ro.product.device",        dev->device },
    { "ro.product.board",         dev->board },
    { "ro.board.platform",        dev->platform },
    { "ro.hardware",              dev->hardware },
    /* OpenGL ES 3.2, encoded as the framework reads it: major<<16 | minor. */
    { "ro.opengles.version",      "196610" },
    /* Both execution engines are installed. These device-wide properties
     * are identical in 32-bit applications and 64-bit system services. */
    { "ro.product.cpu.abi",       "arm64-v8a" },
    { "ro.product.cpu.abi2",      "" },
    { "ro.product.cpu.abilist",   "arm64-v8a,armeabi-v7a,armeabi" },
    { "ro.product.cpu.abilist64", "arm64-v8a" },
    { "ro.product.cpu.abilist32", "armeabi-v7a,armeabi" },
    /* build */
    { "ro.build.type",            "user" },
    { "ro.build.tags",            "release-keys" },
    { "ro.build.user",            "android-build" },
    /* The image's build time: also the modification time of every file it carries. */
    { "ro.build.date",            "Tue Jul  5 12:30:36 UTC 2022" },
    { "ro.build.date.utc",        "1657024236" },
    { "ro.build.host",            "abfarm" },
    { "ro.build.characteristics", "default" },
    { "ro.build.version.incremental", dev->incremental },
    { "ro.build.version.codename",    "REL" },
    { "ro.build.version.security_patch", dev->security_patch },
    /* A retail device boots a locked, verified, non-debuggable image.  The
     * emulator is not an engineering build, so these are 1/0/1, not "". */
    { "ro.secure",                "1" },
    { "ro.debuggable",            "0" },
    { "ro.adb.secure",            "1" },
    { "ro.boot.verifiedbootstate", "green" },
    { "ro.boot.flash.locked",     "1" },
    /* The rest of what a locked, verified Pixel's bootloader and init leave readable. */
    { "ro.boot.vbmeta.device_state", "locked" },
    { "ro.boot.vbmeta.avb_version",  "1.1" },
    { "ro.boot.vbmeta.hash_alg",     "sha256" },
    { "ro.boot.veritymode",       "enforcing" },
    { "apexd.status",             "ready" },
    { "init.svc.adbd",            "stopped" },
    { "ro.bootloader",            "slider-1.2-8326997" },
    /* Since Android 8 the serial is not readable by ordinary apps, and the
     * platform answers Build.UNKNOWN rather than a number. */
    { "ro.serialno",              "unknown" },
    { "gsm.version.baseband",     "unknown" },
    { "ro.build.version.sdk", sdk },
    { "ro.product.first_api_level", "31" },
    { "ro.build.version.release", lunaria_android_release() },
    { "ro.build.version.release_or_codename", lunaria_android_release() },
    { "ro.build.id", build_id },
    { "ro.build.display.id", display },
    { "ro.build.fingerprint", fingerprint },
    { "ro.bootimage.build.fingerprint", fingerprint },
    { "ro.system.build.fingerprint", fingerprint },
    { "ro.vendor.build.fingerprint", fingerprint },
  };

  if (!name) return index < sizeof fixed / sizeof fixed[0] ? fixed[index].name : NULL;
  const char *over = property_override(name);
  if (over) return over;
  for (size_t i = 0; i < sizeof fixed / sizeof fixed[0]; ++i)
    if (!strcmp(name, fixed[i].name)) return fixed[i].value;
  return "";
}

const char *lunaria_android_property(const char *name)
{
  return name && *name ? android_property_entry(name, 0) : "";
}

const char *lunaria_android_property_name(size_t index)
{
  return android_property_entry(NULL, index);
}

/* Every android.os.Build string field is the property of the same name.
 * Spelling the pairing out once keeps the two in step by construction. */
#define LUNARIA_BUILD_FIELD(FIELD, PROPERTY)                                   \
   jstring                                                                     \
   android_os_Build_##FIELD(JNIEnv *env, jobject object)                       \
   {                                                                           \
      assert(env && object);                                                   \
      return (*env)->NewStringUTF(env, lunaria_android_property(PROPERTY));    \
   }

LUNARIA_BUILD_FIELD(MANUFACTURER, "ro.product.manufacturer")
LUNARIA_BUILD_FIELD(MODEL,        "ro.product.model")
LUNARIA_BUILD_FIELD(BRAND,        "ro.product.brand")
LUNARIA_BUILD_FIELD(PRODUCT,      "ro.product.name")
LUNARIA_BUILD_FIELD(BOARD,        "ro.product.board")
LUNARIA_BUILD_FIELD(ID,           "ro.build.id")
LUNARIA_BUILD_FIELD(FINGERPRINT,  "ro.build.fingerprint")
LUNARIA_BUILD_FIELD(TAGS,         "ro.build.tags")
LUNARIA_BUILD_FIELD(TYPE,         "ro.build.type")
LUNARIA_BUILD_FIELD(USER,         "ro.build.user")
LUNARIA_BUILD_FIELD(HOST,         "ro.build.host")
LUNARIA_BUILD_FIELD(BOOTLOADER,   "ro.bootloader")
LUNARIA_BUILD_FIELD(RADIO,        "gsm.version.baseband")
LUNARIA_BUILD_FIELD(UNKNOWN,      "ro.serialno")   /* Build.UNKNOWN == "unknown" */
jstring android_os_Build_CPU_ABI(JNIEnv *env, jobject object)
{
  (void)object;
  return (*env)->NewStringUTF(env, arm_exec_guest_is_64bit() ? "arm64-v8a" : "armeabi-v7a");
}
LUNARIA_BUILD_FIELD(CPU_ABI2,     "ro.product.cpu.abi2")
LUNARIA_BUILD_FIELD(VERSION_SECURITY_PATCH, "ro.build.version.security_patch")
LUNARIA_BUILD_FIELD(VERSION_CODENAME,       "ro.build.version.codename")

/* A field read whose declaring class came back as Object/Class resolves to
 * these aliases; the four fields that already had them are spelled out the
 * same way further down, so the fields added above need them too. */
#define LUNARIA_BUILD_FIELD_ALIAS(FIELD)                                       \
   jstring java_lang_Object_##FIELD(JNIEnv *e, jobject o)                      \
   { return android_os_Build_##FIELD(e, o); }                                  \
   jstring java_lang_Class_##FIELD(JNIEnv *e, jobject o)                       \
   { return android_os_Build_##FIELD(e, o); }

LUNARIA_BUILD_FIELD_ALIAS(FINGERPRINT)
LUNARIA_BUILD_FIELD_ALIAS(TAGS)
LUNARIA_BUILD_FIELD_ALIAS(TYPE)
LUNARIA_BUILD_FIELD_ALIAS(BOARD)
LUNARIA_BUILD_FIELD_ALIAS(BOOTLOADER)
LUNARIA_BUILD_FIELD_ALIAS(CPU_ABI)
LUNARIA_BUILD_FIELD_ALIAS(CPU_ABI2)

jstring
android_os_Build_VERSION_RELEASE(JNIEnv *env, jobject object)
{
  assert(env && object);
  return (*env)->NewStringUTF(env, lunaria_android_release());
}

jint
android_os_Build_VERSION_SDK_INT(JNIEnv *env, jobject object)
{
  assert(env && object);
  return lunaria_sdk_int();
}

jstring
android_os_Build_VERSION_INCREMENTAL(JNIEnv *env, jobject object)
{
  assert(env && object);
  return (*env)->NewStringUTF(env,
                              lunaria_android_property("ro.build.version.incremental"));
}

jstring
android_content_Context_getPackageName(JNIEnv *env, jobject object, va_list args)
{
  assert(env && object);
  return (*env)->NewStringUTF(env, getenv("ANDROID_PACKAGE_NAME"));
}

jstring
android_content_Context_getPackageCodePath(JNIEnv *env, jobject object, va_list args)
{
  assert(env && object);
  return (*env)->NewStringUTF(env, lunaria_android_apk_path());
}

jstring
android_content_Context_getPackageResourcePath(JNIEnv *env, jobject object, va_list args)
{
  /* ContextImpl returns LoadedApk's resource APK. This installation uses the
   * same base APK for code and resources, as does ApplicationInfo.publicSourceDir.
   * JNI framework calls need this entry too: external framework classes do
   * not execute through the dex method lookup. */
  assert(env && object);
  (void)args;
  return (*env)->NewStringUTF(env, lunaria_android_apk_path());
}

jstring
android_content_pm_PackageInfo_versionName(JNIEnv *env, jobject object)
{
  assert(env && object);
  /* The installed package's own version, not a literal: native code and
   * bytecode compare what they read here against the manifest. */
  const char *name = NULL;
  arm_exec_apk_version(NULL, &name);
  return (*env)->NewStringUTF(env, name ? name : "1.0");
}

struct cached_file_spec {
  const char *environment, *fallback_environment, *fallback;
  bool make_directory;
};

static void cached_file_initialize(JNIEnv *env, jobject file, void *data)
{
  (void)env;
  const struct cached_file_spec *spec = data;
  const char *path = getenv(spec->environment);
  if ((!path || !*path) && spec->fallback_environment)
    path = getenv(spec->fallback_environment);
  if (!path || !*path) path = spec->fallback;
  char guest[PATH_MAX];
  const char *published=arm_exec_unmap_host_path(path,guest,sizeof guest);
  if(published)jni_file_set_path(file,published);
  if (spec->make_directory) luna_file_mkdir(path, 0755);
}

jobject
android_content_Context_getExternalFilesDir(JNIEnv *env, jobject object, va_list args)
{
  assert(env && object);
  (void)args;
  static jobject sv;
  static struct cached_file_spec spec = {"ANDROID_EXTERNAL_FILES_DIR", NULL, "/tmp", false};
  return jvm_cached_object_init(env, &sv, "java/io/File", cached_file_initialize, &spec);
}

jobject
android_content_Context_getFilesDir(JNIEnv *env, jobject object, va_list args)
{
  assert(env && object);
  (void)args;
  static jobject sv;
  static struct cached_file_spec spec = {"ANDROID_FILES_DIR", "ANDROID_EXTERNAL_FILES_DIR", "/tmp", false};
  return jvm_cached_object_init(env, &sv, "java/io/File", cached_file_initialize, &spec);
}

static jobject
lunaria_application_info(JNIEnv *env)
{
  static jobject sv;
  return jvm_cached_object(env, &sv, "android/content/pm/ApplicationInfo");
}

jobject
android_content_Context_getApplicationInfo(JNIEnv *env, jobject object, va_list args)
{
  assert(env && object);
  (void)args;
  /* Context and PackageManager describe the same installed application.
   * Keep one object identity, as Android's cached LoadedApk normally does. */
  return lunaria_application_info(env);
}

/* PackageItemInfo.packageName is inherited by ApplicationInfo.  Android
 * always fills it on the object returned by Context.getApplicationInfo().
 * The object above is intentionally lightweight and its other public fields
 * are supplied by these JNI field accessors, but packageName used to be the
 * one missing identity field.  Native SDKs consequently observed null while
 * Context.getPackageName() and PackageManager reported the installed name. */
jstring
android_content_pm_ApplicationInfo_packageName(JNIEnv *env, jobject object)
{
  assert(env && object);
  const char *name = getenv("ANDROID_PACKAGE_NAME");
  return (*env)->NewStringUTF(env, (name && *name) ? name : "");
}

/* packageName is declared by PackageItemInfo and inherited by
 * ApplicationInfo; JNI field lookup uses the declaring class name. */
jstring
android_content_pm_PackageItemInfo_packageName(JNIEnv *env, jobject object)
{
  return android_content_pm_ApplicationInfo_packageName(env, object);
}

/* ApplicationInfo split arrays.  ANDROID_SPLIT_APKS is the installed split
 * table prepared by the package installer/launcher as
 * "name|path;name|path".  Android exposes parallel, equally-sized arrays;
 * returning NULL here describes a monolithic install and makes native SDKs
 * omit split APKs from their package identity and integrity inputs. */
struct lunaria_split_name {
  const char *name;
  size_t length;
};

static int lunaria_split_name_compare(const void *left, const void *right)
{
  const struct lunaria_split_name *a = left, *b = right;
  size_t common = a->length < b->length ? a->length : b->length;
  int order = memcmp(a->name, b->name, common);
  if (order) return order;
  return a->length < b->length ? -1 : a->length > b->length ? 1 : 0;
}

static jobjectArray
lunaria_application_info_splits(JNIEnv *env, int names)
{
  const char *table = getenv("ANDROID_SPLIT_APKS");
  size_t capacity = 0, count = 0;
  for (const char *p = table; p && *p; ) {
    const char *end = strchr(p, ';');
    if (!end) end = p + strlen(p);
    if (memchr(p, '|', (size_t)(end - p))) ++capacity;
    p = *end ? end + 1 : end;
  }
  struct lunaria_split_name *entries =
    capacity ? calloc(capacity, sizeof *entries) : NULL;
  if (capacity && !entries) return NULL;
  for (const char *p = table; p && *p; ) {
    const char *end = strchr(p, ';');
    if (!end) end = p + strlen(p);
    const char *bar = memchr(p, '|', (size_t)(end - p));
    if (bar && bar != p) {
      entries[count].name = p;
      entries[count].length = (size_t)(bar - p);
      ++count;
    }
    p = *end ? end + 1 : end;
  }
  qsort(entries, count, sizeof *entries, lunaria_split_name_compare);
  jclass string_class = (*env)->FindClass(env, "java/lang/String");
  jobjectArray out = (*env)->NewObjectArray(env, (jsize)count,
                     string_class, NULL);
  if (!out) {
    free(entries);
    return NULL;
  }
  for (size_t i = 0; i < count; ++i) {
    size_t length = entries[i].length;
    const char *base = lunaria_android_apk_dir();
    size_t base_len = strlen(base);
    size_t needed = base_len + sizeof "/split_.apk" + length;
    char *value = malloc(needed);
    if (!value) break;
    if (names) {
      memcpy(value, entries[i].name, length);
      value[length] = '\0';
    } else {
      snprintf(value, needed, "%s/split_%.*s.apk", base,
               (int)length, entries[i].name);
    }
    jstring s = (*env)->NewStringUTF(env, value);
    if (s) (*env)->SetObjectArrayElement(env, out, (jsize)i, s);
    free(value);
  }
  free(entries);
  return out;
}

jobjectArray
android_content_pm_ApplicationInfo_splitNames(JNIEnv *env, jobject object)
{
  assert(env && object);
  return lunaria_application_info_splits(env, 1);
}

jobjectArray
android_content_pm_ApplicationInfo_splitSourceDirs(JNIEnv *env, jobject object)
{
  assert(env && object);
  return lunaria_application_info_splits(env, 0);
}

jobjectArray
android_content_pm_ApplicationInfo_splitPublicSourceDirs(JNIEnv *env, jobject object)
{
  assert(env && object);
  return lunaria_application_info_splits(env, 0);
}

/* ApplicationInfo.sourceDir — the base APK path. */
jstring
android_content_pm_ApplicationInfo_sourceDir(JNIEnv *env, jobject object)
{
  assert(env && object);
  return (*env)->NewStringUTF(env, lunaria_android_apk_path());
}

jstring
android_content_pm_ApplicationInfo_publicSourceDir(JNIEnv *env, jobject object)
{
  return android_content_pm_ApplicationInfo_sourceDir(env, object);
}

/* ApplicationInfo.dataDir is the package's private data root (the parent of
 * Context.getFilesDir()), never an empty string. */
jstring
android_content_pm_ApplicationInfo_dataDir(JNIEnv *env, jobject object)
{
  assert(env && object);
  return (*env)->NewStringUTF(env, lunaria_android_data_path());
}

jobject
android_content_pm_ApplicationInfo_storageUuid(JNIEnv *env, jobject object)
{
  assert(env && object);
  jclass cls = (*env)->FindClass(env, "android/os/storage/StorageManager");
  if (!cls) return NULL;
  jfieldID field = (*env)->GetStaticFieldID(env, cls, "UUID_DEFAULT", "Ljava/util/UUID;");
  jobject uuid = field ? (*env)->GetStaticObjectField(env, cls, field) : NULL;
  (*env)->DeleteLocalRef(env, cls);
  return uuid;
}

jstring
android_content_pm_ApplicationInfo_nativeLibraryDir(JNIEnv *env, jobject object)
{
  assert(env && object);
  return (*env)->NewStringUTF(env, lunaria_android_native_lib_path());
}

jobject
android_content_Context_getCacheDir(JNIEnv *env, jobject object, va_list args)
{
  assert(env && object);
  (void)args;
  static jobject sv;
  static struct cached_file_spec spec = {"ANDROID_CACHE_DIR", NULL, "/tmp/lunaria-cache", true};
  return jvm_cached_object_init(env, &sv, "java/io/File", cached_file_initialize, &spec);
}

jobject
android_content_Context_getExternalCacheDir(JNIEnv *env, jobject object, va_list args)
{
  assert(env && object);
  (void)args;
  static jobject sv;
  static struct cached_file_spec spec = {"ANDROID_EXTERNAL_CACHE_DIR", NULL, "/tmp/lunaria-ext-cache", true};
  return jvm_cached_object_init(env, &sv, "java/io/File", cached_file_initialize, &spec);
}

jobject
jni_context_get_dir(JNIEnv *env, jstring name, jint mode)
{
  if (lunaria_app_target_sdk() >= 24 && (mode & 3)) {
    (*env)->ThrowNew(env, (*env)->FindClass(env, "java/lang/SecurityException"),
                     (mode & 1) ? "MODE_WORLD_READABLE no longer supported"
                                : "MODE_WORLD_WRITEABLE no longer supported");
    return NULL;
  }

  const char *utf = name ? (*env)->GetStringUTFChars(env, name, NULL) : "null";
  if (!utf) return NULL;
  char path[PATH_MAX];
  const bool invalid = strchr(utf, '/') != NULL;
  int length = snprintf(path, sizeof path, "%s/app_%s", lunaria_android_data_path(), utf);
  if (name) (*env)->ReleaseStringUTFChars(env, name, utf);
  if (invalid || length < 0 || (size_t)length >= sizeof path) {
    (*env)->ThrowNew(env, (*env)->FindClass(env, "java/lang/IllegalArgumentException"),
                     invalid ? "Name contains a path separator" : "Path is too long");
    return NULL;
  }

  char mapped[PATH_MAX];
  const char *host = arm_exec_map_guest_path(path, mapped, sizeof mapped);
  const unsigned permissions = 0771 | ((mode & 1) ? 0004 : 0) | ((mode & 2) ? 0002 : 0);
  if (host && luna_file_mkdir(host, permissions) == 0)
    (void)luna_file_chmodat(LUNA_AT_FDCWD, host, permissions, 0);
  jobject file = (*env)->AllocObject(env, (*env)->FindClass(env, "java/io/File"));
  jni_file_set_path(file, path);
  return file;
}

jobject
android_content_Context_getDir(JNIEnv *env, jobject object, va_list args)
{
  assert(env && object);
  if (!JVM_VA_HAS_ARGS(args)) return NULL;
  jstring name = va_arg(args, jstring);
  jint mode = va_arg(args, jint);
  return jni_context_get_dir(env, name, mode);
}

jstring
android_net_Uri_decode(JNIEnv *env, jobject object, va_list args)
{
  assert(env && object);
  if (!JVM_VA_HAS_ARGS(args)) return NULL;
  jstring str = va_arg(args, jstring);
  (*env)->GetStringUTFChars(env, str, NULL);
  return str;
}

jstring
android_net_Uri_encode(JNIEnv *env, jobject object, va_list args)
{
  assert(env && object);
  if (!JVM_VA_HAS_ARGS(args)) return NULL;
  jstring str = va_arg(args, jstring);
  (*env)->GetStringUTFChars(env, str, NULL);
  return str;
}

jintArray
android_view_InputDevice_getDeviceIds(JNIEnv *env, jobject object, va_list args)
{
  assert(env && object);
  return (*env)->NewIntArray(env, 1);
}

/* InputDevice.getDevice(int id) — static.  Unity probes the source device of
 * every injected MotionEvent to classify it (touchscreen/keyboard/…); a NULL
 * here makes it drop the event, so return a singleton InputDevice stub. */
static jobject
input_device_singleton(JNIEnv *env)
{
  static jobject sv;
  return jvm_cached_object(env, &sv, "android/view/InputDevice");
}

jobject
android_view_InputDevice_getDevice(JNIEnv *env, jobject object, va_list args)
{
  assert(env && object);
  return input_device_singleton(env);
}

/* InputEvent.getDevice() — the device an event came from.  On Android every
 * touch event names the touchscreen that produced it, never null; Unity asks
 * for it while it queues an injected MotionEvent.  The device is the same
 * singleton InputDevice.getDevice(int) hands out. */
jobject
android_view_InputEvent_getDevice(JNIEnv *env, jobject object, va_list args)
{
  assert(env && object);
  return input_device_singleton(env);
}

jobject
android_view_MotionEvent_getDevice(JNIEnv *env, jobject object, va_list args)
{
  return android_view_InputEvent_getDevice(env, object, args);
}

jint
android_view_InputDevice_getSources(JNIEnv *env, jobject object, va_list args)
{
  assert(env && object);
  return 0x00001002; // SOURCE_TOUCHSCREEN
}

jint
android_view_InputDevice_getSource(JNIEnv *env, jobject object, va_list args)
{
  assert(env && object);
  return 0x00001002; // SOURCE_TOUCHSCREEN
}

jint
android_view_InputDevice_getId(JNIEnv *env, jobject object, va_list args)
{
  assert(env && object);
  return 0;
}

jstring
android_view_InputDevice_getName(JNIEnv *env, jobject object, va_list args)
{
  assert(env && object);
  return (*env)->NewStringUTF(env, "lunaria-touchscreen");
}

/* KeyCharacterMap.load(int deviceId) — static; Unity loads it for key events.
 * Return a stub object so the probe succeeds. */
jobject
android_view_KeyCharacterMap_load(JNIEnv *env, jobject object, va_list args)
{
  assert(env && object);
  static jobject sv;
  return jvm_cached_object(env, &sv, "android/view/KeyCharacterMap");
}

jint
android_view_InputEvent_getSource(JNIEnv *env, jobject object, va_list args)
{
  assert(env && object);
  return 0x00001002; // SOURCE_TOUCHSCREEN
}

jint
android_view_InputEvent_getDeviceId(JNIEnv *env, jobject object, va_list args)
{
  assert(env && object);
  return 0;
}

/* Unity 2023 resolves the InputEvent getters against the MotionEvent class
 * (GetMethodID on the event's own class), which forms these symbol names —
 * without them getSource() fell back to 0 and the touchscreen filter in
 * nativeInjectEvent rejected every injected tap. */
jint
android_view_MotionEvent_getSource(JNIEnv *env, jobject object, va_list args)
{
  assert(env && object);
  return 0x00001002; // SOURCE_TOUCHSCREEN
}

/* MotionEvent is a value object: each sample is its own JVM_OBJECT_MOTION with
 * action/coords/times stored in jvm_object::motion.  Getters read that payload
 * only — never a process-global "current touch".  Unity keeps the jobject and
 * consults it again during PlayerLoop, often frames after nativeInjectEvent. */

static const lunaria_touch_event *
motion_payload(JNIEnv *env, jobject object)
{
  static _Thread_local lunaria_touch_event scratch;
  struct jvm *jvm = jnienv_get_jvm(env);
  return jvm && jvm_motion_event_read(jvm, object, &scratch) ? &scratch : NULL;
}

jobject
android_view_MotionEvent_obtain(JNIEnv *env, jclass clazz, va_list args)
{
  assert(env && clazz);
  struct jvm *jvm = jnienv_get_jvm(env);
  jobject src = va_arg(args, jobject);
  lunaria_touch_event ev = {0};
  bool valid = jvm && jvm_motion_event_read(jvm, src, &ev);
  if (getenv("LUNARIA_TOUCH_DIAG"))
    fprintf(stderr, "[motion] obtain source=%p valid=%d action=%d x=%.0f y=%.0f\n",
            src, valid, ev.action, ev.x, ev.y);
  if (!valid)
    return NULL;
  return jvm_new_motion_event(jvm, &ev);
}

void
android_view_MotionEvent_recycle(JNIEnv *env, jobject object, va_list args)
{
  assert(env && object);
  (void)args;
}


jint
android_view_MotionEvent_getAction(JNIEnv *env, jobject object, va_list args)
{
  assert(env && object);
  const lunaria_touch_event *ev = motion_payload(env, object);
  return ev ? ev->action : 0;
}

jint
android_view_MotionEvent_getActionMasked(JNIEnv *env, jobject object, va_list args)
{
  assert(env && object);
  const lunaria_touch_event *ev = motion_payload(env, object);
  return ev ? (ev->action & 0xff) : 0;
}

jint
android_view_MotionEvent_getActionIndex(JNIEnv *env, jobject object, va_list args)
{
  assert(env && object);
  const lunaria_touch_event *ev = motion_payload(env, object);
  return ev ? ((ev->action >> 8) & 0xff) : 0;
}

jfloat
android_view_MotionEvent_getX(JNIEnv *env, jobject object, va_list args)
{
  assert(env && object);
  const lunaria_touch_event *ev = motion_payload(env, object);
  return ev ? ev->x : 0.f;
}

jfloat
android_view_MotionEvent_getY(JNIEnv *env, jobject object, va_list args)
{
  assert(env && object);
  const lunaria_touch_event *ev = motion_payload(env, object);
  return ev ? ev->y : 0.f;
}

jfloat
android_view_MotionEvent_getRawX(JNIEnv *env, jobject object, va_list args)
{
  assert(env && object);
  const lunaria_touch_event *ev = motion_payload(env, object);
  return ev ? ev->x : 0.f;
}

jfloat
android_view_MotionEvent_getRawY(JNIEnv *env, jobject object, va_list args)
{
  assert(env && object);
  const lunaria_touch_event *ev = motion_payload(env, object);
  return ev ? ev->y : 0.f;
}

jint
android_view_MotionEvent_getPointerCount(JNIEnv *env, jobject object, va_list args)
{
  assert(env && object);
  return luna_event_count(motion_payload(env, object));
}

jint
android_view_MotionEvent_getPointerId(JNIEnv *env, jobject object, va_list args)
{
  assert(env && object);
  return luna_event_id(motion_payload(env, object), va_arg(args, int));
}

jlong
android_view_MotionEvent_getEventTime(JNIEnv *env, jobject object, va_list args)
{
  assert(env && object);
  const lunaria_touch_event *ev = motion_payload(env, object);
  return ev ? (jlong)ev->event_ms : 0;
}

jlong
android_view_MotionEvent_getDownTime(JNIEnv *env, jobject object, va_list args)
{
  assert(env && object);
  const lunaria_touch_event *ev = motion_payload(env, object);
  return ev ? (jlong)ev->down_ms : 0;
}

jint
android_view_MotionEvent_getMetaState(JNIEnv *env, jobject object, va_list args)
{
  assert(env && object);
  return 0;
}

jint
android_view_MotionEvent_getDeviceId(JNIEnv *env, jobject object, va_list args)
{
  assert(env && object);
  return 0;
}

jfloat
android_view_MotionEvent_getPressure(JNIEnv *env, jobject object, va_list args)
{
  assert(env && object);
  const lunaria_touch_event *ev = motion_payload(env, object);
  return luna_event_axis(ev,2,0);
}

jint
android_view_MotionEvent_getToolType(JNIEnv *env, jobject object, va_list args)
{
  assert(env && object);
  return 1; /* TOOL_TYPE_FINGER */
}

jint
android_view_MotionEvent_getHistorySize(JNIEnv *env, jobject object, va_list args)
{
  assert(env && object);
  return 0; /* mouse-injected events carry no historical samples */
}

/* DisplayMetrics fields — Unity reads these to transform touch coordinates
 * into the rendering surface space.  Returning 0 (unimplemented) made every
 * touch collapse to (0,0)/get dropped. */
jint
android_util_DisplayMetrics_widthPixels(JNIEnv *env, jobject object)
{
  assert(env && object);
  return arm_exec_fb_width();
}

jint
android_util_DisplayMetrics_heightPixels(JNIEnv *env, jobject object)
{
  assert(env && object);
  return arm_exec_fb_height();
}

/* ---------------------------------------------------------------------------
 * Application startup / packaging queries.
 *
 * Unity's bootstrap (UnityPlayer.initJni → AndroidJavaClass reflection) probes
 * the launch Intent, the OBB expansion dirs and the package version on every
 * frame until they resolve.  When these were unimplemented the bridge handed
 * back wrong-typed handles, the managed code never finished init, and the
 * Boehm GC expanded its heap by 1 MB blocks without bound → std::bad_alloc.
 * Returning valid (empty) stubs lets the probe complete so init runs once.
 * ------------------------------------------------------------------------- */

/* Activity.getIntent() → a non-null Intent stub (real Activities never return
 * null here, so the caller would otherwise NPE / loop). */
jobject
android_app_Activity_getIntent(JNIEnv *env, jobject object, va_list args)
{
  assert(env && object);
  static jobject sv;
  return jvm_cached_object(env, &sv, "android/content/Intent");
}

jobject
android_content_Context_getObbDir(JNIEnv *env, jobject object, va_list args)
{
  assert(env && object);
  (void)args;
  static jobject sv;
  static struct cached_file_spec spec = {"ANDROID_EXTERNAL_OBB_DIR", NULL, "/tmp/lunaria-obb", false};
  return jvm_cached_object_init(env, &sv, "java/io/File", cached_file_initialize, &spec);
}

jobjectArray
android_content_Context_getObbDirs(JNIEnv *env, jobject object, va_list args)
{
  assert(env && object);
  jobject dir = android_content_Context_getObbDir(env, object, args);
  return (*env)->NewObjectArray(env, 1, (*env)->FindClass(env, "java/io/File"), dir);
}

/* File.getAbsolutePath() → stored path for this File object. */
jstring
java_io_File_getAbsolutePath(JNIEnv *env, jobject object, va_list args)
{
  assert(env && object);
  (void)args;
  return jni_file_path_string(env, object);
}

/* Context.getSystemService(name).
 *
 * The JNI A-entry bridge converts jvalue[] into a real va_list before reaching
 * host stubs, so inspect the service name and preserve Android's runtime type.
 * Returning one WindowManager for every name made casts such as
 * (InputManager)getSystemService(INPUT_SERVICE) lose the receiver at the
 * dvm/JNI boundary and fail later with a misleading null-receiver exception. */
jobject
android_content_Context_getSystemService(JNIEnv *env, jobject object, va_list args)
{
  assert(env && object);
  if (!JVM_VA_HAS_ARGS(args))
    return NULL;

  /* Share the context-owned service and virtual wrapper dispatch with Java.
   * The legacy table below is only needed when the DVM is disabled. */
  if (dvm_jni_mode() != DVM_JNI_OFF) {
    jclass cls = (*env)->GetObjectClass(env, object);
    const char *name = cls ? jvm_get_class_name(jnienv_get_jvm(env), cls) : NULL;
    jvalue out = { 0 };
    va_list copy;
    va_copy(copy, args);
    bool handled = name && dvm_jni_invoke(env, name, "getSystemService",
                                          "(Ljava/lang/String;)Ljava/lang/Object;", object, false, &copy, NULL, &out);
    va_end(copy);
    if (cls) (*env)->DeleteLocalRef(env, cls);
    if (handled) return out.l;
  }

  jstring service = va_arg(args, jstring);
  const char *name = service ? (*env)->GetStringUTFChars(env, service, NULL) : NULL;
  if (!name)
    return NULL;

  struct service_entry {
    const char *name;
    const char *class_name;
    jobject instance;
  };
  static struct service_entry services[] = {
    { "window",       "android/view/WindowManager", NULL },
    { "input",        "android/hardware/input/InputManager", NULL },
    { "sensor",       "android/hardware/SensorManager", NULL },
    { "connectivity", "android/net/ConnectivityManager", NULL },
    { "activity",     "android/app/ActivityManager", NULL },
    { "audio",        "android/media/AudioManager", NULL },
    { "wifi",         "android/net/wifi/WifiManager", NULL },
    { "notification", "android/app/NotificationManager", NULL },
    { "display",      "android/hardware/display/DisplayManager", NULL },
    { "power",        "android/os/PowerManager", NULL },
    { "vibrator",     "android/os/Vibrator", NULL },
    { "vibrator_manager", "android/os/VibratorManager", NULL },
    { "input_method", "android/view/inputmethod/InputMethodManager", NULL },
    { "clipboard",    "android/content/ClipboardManager", NULL },
    { "user",         "android/os/UserManager", NULL },
    { "jobscheduler", "android/app/job/JobScheduler", NULL },
  };

  jobject result = NULL;
  for (size_t i = 0; i < sizeof services / sizeof services[0]; ++i) {
    if (strcmp(name, services[i].name))
      continue;
    result = jvm_cached_object(env, &services[i].instance,
                               services[i].class_name);
    break;
  }
  (*env)->ReleaseStringUTFChars(env, service, name);
  return result;
}

/* Context.getPackageManager() → a PackageManager stub. */
jobject
android_content_Context_getPackageManager(JNIEnv *env, jobject object, va_list args)
{
  assert(env && object);
  static jobject sv;
  return jvm_cached_object(env, &sv, "android/content/pm/PackageManager");
}

/* PackageManager.getPackageInfo(name, flags).  The bytecode VM owns the
 * PackageInfo a device answers with (signing certificates, versions, splits,
 * permissions); native callers and Java callers must read the same one. */
jobject
android_content_pm_PackageManager_getPackageInfo(JNIEnv *env, jobject object, va_list args)
{
  assert(env && object);
  if (!JVM_VA_HAS_ARGS(args)) return NULL;
  jstring name = va_arg(args, jstring);
  jint flags = va_arg(args, jint);
  return dvm_jni_package_info(env, name, flags);
}

/* Native and bytecode callers share package visibility, metadata, and the
 * pending NameNotFoundException for a package absent from the device. */
jobject
android_content_pm_PackageManager_getApplicationInfo(JNIEnv *env,
    jobject object,
    va_list args)
{
  assert(env && object);
  if (!JVM_VA_HAS_ARGS(args)) return NULL;
  jstring name = va_arg(args, jstring);
  jint flags = va_arg(args, jint);
  return dvm_jni_application_info(env, name, flags);
}

/* PackageInfo.versionCode — read as an int field. */
jint
android_content_pm_PackageInfo_versionCode(JNIEnv *env, jobject object)
{
  assert(env && object);
  int32_t code = 1;
  arm_exec_apk_version(&code, NULL);
  return code;
}

/* android.os.Environment.getExternalStorageState() → "mounted".
 * Unity checks if external storage is available before writing cache files. */
jstring
android_os_Environment_getExternalStorageState(JNIEnv *env, jclass cls, va_list args)
{
  (void)cls;
  (void)args;
  return (*env)->NewStringUTF(env, "mounted");
}

/* android.os.Environment.MEDIA_MOUNTED — static String field "mounted". */
jstring
android_os_Environment_MEDIA_MOUNTED(JNIEnv *env, jobject obj)
{
  (void)obj;
  return (*env)->NewStringUTF(env, "mounted");
}

/* ApplicationErrorReport.getErrorReportReceiver(Context, String, ApplicationErrorReport)
 * → the ComponentName of the system crash-report handler.  Unity's bootstrap
 * queries this to decide whether to forward native crashes to the platform error
 * reporter.  In headless emulation there is no such receiver, so return NULL —
 * "no report receiver" — which is the same answer a real device gives when error
 * reporting is disabled.  Returning a valid (NULL) answer stops the engine from
 * re-running the FindClass(ApplicationErrorReport)+probe dance every frame.
 *
 * Reached via GetStaticObjectField, so the bridge invokes us as (env, class); the
 * extra method-style va_list argument (if any) is ignored. */
jobject
android_app_ApplicationErrorReport_getErrorReportReceiver(JNIEnv *env, jobject object)
{
  (void)env;
  (void)object;
  return NULL;
}

/* Activity.executeMainThreadJobs() — Unity calls this from its render thread to
 * drain Java callbacks queued on the main thread.  In our headless emulation the
 * ARM game loop IS the "main thread", so all queued work has already run. */
void
android_app_Activity_executeMainThreadJobs(JNIEnv *env, jobject object, va_list args)
{
  (void)env;
  (void)object;
  (void)args;
}

/* Activity.executeGLThreadJobs() — Unity 4 stores this method ID during initJni
 * and calls it from nativeRender when GfxDevice work is pending on the GL queue.
 * Real Android: UnityPlayerActivity forwards to UnityPlayer, which polls
 * mPendingTasks and runs each Runnable.  We mirror that via arm_exec. */
void
android_app_Activity_executeGLThreadJobs(JNIEnv *env, jobject object, va_list args)
{
  (void)env;
  (void)object;
  (void)args;
  arm_exec_drain_gl_thread_jobs();
}

/* Activity.kill() — Unity calls this to terminate a background service or process.
 * In emulation there is no real Android process to kill; just return. */
void
android_app_Activity_kill(JNIEnv *env, jobject object, va_list args)
{
  (void)env;
  (void)object;
  (void)args;
}

/* Looper.getMainLooper() — static call; returns a stub so new Handler(looper)
 * gets a non-null argument and does not abort. */
jobject
android_os_Looper_getMainLooper(JNIEnv *env, jobject object, va_list args)
{
  (void)args;
  static jobject sv;
  return jvm_cached_object(env, &sv, "android/os/Looper");
}

/* Context.getResources() → Resources → Configuration.
 *
 * Both UE (FAndroidMisc locale/orientation queries) and the Netmarble SDK walk
 * Context.getResources().getConfiguration() and then read fields off the
 * result.  With getResources() unimplemented the chain yielded a NULL
 * Configuration and the very next GetObjectField aborted the process, so this
 * has to be a real object, not a missing method. */
jobject
android_content_res_Resources_getConfiguration(JNIEnv *env, jobject object, va_list args)
{
  (void)object;
  (void)args;
  static jobject sv;
  return jvm_cached_object(env, &sv, "android/content/res/Configuration");
}

void android_view_Display_fillMetrics(JNIEnv *e, jobject out); /* defined below */
static void cached_metrics_initialize(JNIEnv *env, jobject metrics, void *data)
{
  (void)data;
  android_view_Display_fillMetrics(env, metrics);
}


jobject
android_content_res_Resources_getDisplayMetrics(JNIEnv *env, jobject object, va_list args)
{
  (void)object;
  (void)args;
  static jobject sv;
  return jvm_cached_object_init(env, &sv, "android/util/DisplayMetrics",
                                cached_metrics_initialize, NULL);
}

jobject
android_content_Context_getResources(JNIEnv *env, jobject object, va_list args)
{
  (void)object;
  (void)args;
  static jobject sv;
  return jvm_cached_object(env, &sv, "android/content/res/Resources");
}

/* Context.getAssets().
 *
 * There was no stub at all, so bytecode asking its own Activity for the asset
 * manager got null — Epic's GameActivity says as much on every start ("No
 * reference to asset manager found!") and every Java-side reader of a packaged
 * asset was dead before it began.  The native side has its own AAssetManager,
 * which is why this went unnoticed; the object handed back here is what the
 * VM's own AssetManager implementation hangs off. */
jobject
android_content_Context_getAssets(JNIEnv *env, jobject object, va_list args)
{
  (void)object;
  (void)args;
  static jobject sv;
  return jvm_cached_object(env, &sv, "android/content/res/AssetManager");
}

/* Configuration fields.  These are read through GetObjectField/GetIntField,
 * which resolve `<class>_<field>` the same way methods do, so a field reads as
 * a (JNIEnv*, jobject) getter. */
jobject
android_content_res_Configuration_locale(JNIEnv *env, jobject object)
{
  (void)object;
  return runtime_default_locale(env);
}

/* Configuration.ORIENTATION_PORTRAIT == 1, ORIENTATION_LANDSCAPE == 2. */
jint
android_content_res_Configuration_orientation(JNIEnv *env, jobject object)
{
  (void)env;
  (void)object;
  return arm_exec_fb_width() >= arm_exec_fb_height() ? 2 : 1;
}

/* SCREENLAYOUT_SIZE_NORMAL | SCREENLAYOUT_LONG_NO | SCREENLAYOUT_LAYOUTDIR_LTR */
jint android_content_res_Configuration_screenLayout(JNIEnv *env, jobject o)
{
  (void)env;
  (void)o;
  return 0x02 | 0x10 | 0x40;
}
/* dp = px x 160 / densityDpi, as fillMetrics() reports. */
jint android_content_res_Configuration_screenWidthDp(JNIEnv *env, jobject o)
{
  (void)env;
  (void)o;
  return (jint)((long)arm_exec_fb_width() * 160 / lunaria_screen()->density);
}
jint android_content_res_Configuration_screenHeightDp(JNIEnv *env, jobject o)
{
  (void)env;
  (void)o;
  return (jint)((long)arm_exec_fb_height() * 160 / lunaria_screen()->density);
}
jint android_content_res_Configuration_smallestScreenWidthDp(JNIEnv *env, jobject o)
{
  (void)env;
  (void)o;
  const int w = arm_exec_fb_width(), h = arm_exec_fb_height();
  return (jint)((long)(w < h ? w : h) * 160 / lunaria_screen()->density);
}
jint android_content_res_Configuration_densityDpi(JNIEnv *env, jobject o)
{
  (void)env;
  (void)o;
  return lunaria_screen()->density;
}
jfloat android_content_res_Configuration_fontScale(JNIEnv *env, jobject o)
{
  (void)env;
  (void)o;
  return 1.0f;
}
/* UI_MODE_TYPE_NORMAL | UI_MODE_NIGHT_NO */
jint android_content_res_Configuration_uiMode(JNIEnv *env, jobject o)
{
  (void)env;
  (void)o;
  return 0x01 | 0x10;
}
/* No SIM: mcc/mnc are 0 on a device without a mobile network. */
jint android_content_res_Configuration_mcc(JNIEnv *env, jobject o)
{
  (void)env;
  (void)o;
  return 0;
}
jint android_content_res_Configuration_mnc(JNIEnv *env, jobject o)
{
  (void)env;
  (void)o;
  return 0;
}
/* KEYBOARD_NOKEYS / TOUCHSCREEN_FINGER / NAVIGATION_NONAV */
jint android_content_res_Configuration_keyboard(JNIEnv *env, jobject o)
{
  (void)env;
  (void)o;
  return 1;
}
jint android_content_res_Configuration_touchscreen(JNIEnv *env, jobject o)
{
  (void)env;
  (void)o;
  return 3;
}
jint android_content_res_Configuration_navigation(JNIEnv *env, jobject o)
{
  (void)env;
  (void)o;
  return 1;
}

/* Context.MODE_PRIVATE — static int constant (0).  Read via GetStaticIntField;
 * the default (0) is already correct, but provide it explicitly so the symbol
 * resolves and stops the "unimplemented symbol" probe each frame. */
jint
android_content_Context_MODE_PRIVATE(JNIEnv *env, jobject object)
{
  (void)env;
  (void)object;
  return 0;
}

/* ApplicationInfo.minSdkVersion / targetSdkVersion — int fields read by Unity's
 * startup to log "Min/Target API Level".  When unimplemented they returned 0,
 * which Unity treats as an unconfigured app.  Report levels consistent with
 * the platform version so the engine takes its normal (modern-API) path. */
jint
android_content_pm_ApplicationInfo_minSdkVersion(JNIEnv *env, jobject object)
{
  (void)env;
  (void)object;
  /* Unity 2023's floor, but never above what the platform reports: an app
   * whose minSdk exceeds the device's SDK_INT could not have been installed. */
  return lunaria_app_min_sdk();
}

jint
android_content_pm_ApplicationInfo_targetSdkVersion(JNIEnv *env, jobject object)
{
  (void)env;
  (void)object;
  return lunaria_app_target_sdk();
}

/* AlertDialog.Builder fluent setters — each returns the builder itself so the
 * `new Builder(ctx).setTitle(..).setMessage(..).setPositiveButton(..).show()`
 * chain keeps a valid handle instead of a NULL that the guest would then
 * dereference (wild jump).  create() yields an AlertDialog stub; show() is a
 * no-op in headless emulation. */
jobject android_app_AlertDialog_Builder_setTitle(JNIEnv *env, jobject object, va_list args)          {
  (void)env;
  (void)args;
  return object;
}
jobject android_app_AlertDialog_Builder_setMessage(JNIEnv *env, jobject object, va_list args)        {
  (void)env;
  (void)args;
  return object;
}
jobject android_app_AlertDialog_Builder_setPositiveButton(JNIEnv *env, jobject object, va_list args) {
  (void)env;
  (void)args;
  return object;
}
jobject android_app_AlertDialog_Builder_setNegativeButton(JNIEnv *env, jobject object, va_list args) {
  (void)env;
  (void)args;
  return object;
}
jobject android_app_AlertDialog_Builder_setNeutralButton(JNIEnv *env, jobject object, va_list args)  {
  (void)env;
  (void)args;
  return object;
}
jobject android_app_AlertDialog_Builder_setCancelable(JNIEnv *env, jobject object, va_list args)     {
  (void)env;
  (void)args;
  return object;
}
jobject android_app_AlertDialog_Builder_setIcon(JNIEnv *env, jobject object, va_list args)           {
  (void)env;
  (void)args;
  return object;
}

jobject
android_app_AlertDialog_Builder_create(JNIEnv *env, jobject object, va_list args)
{
  assert(env && object);
  (void)args;
  static jobject sv;
  return jvm_cached_object(env, &sv, "android/app/AlertDialog");
}

jobject
android_app_AlertDialog_Builder_show(JNIEnv *env, jobject object, va_list args)
{
  return android_app_AlertDialog_Builder_create(env, object, args);
}

/* ---- android.content.Context static String fields ----
 * Read via GetStaticObjectField; the bridge calls these as (JNIEnv*, jobject).
 * These are service-name keys passed to getSystemService(). */
jstring
android_content_Context_POWER_SERVICE(JNIEnv *env, jobject obj)
{
  (void)obj;
  return (*env)->NewStringUTF(env, "power");
}

jstring
android_content_Context_WINDOW_SERVICE(JNIEnv *env, jobject obj)
{
  (void)obj;
  return (*env)->NewStringUTF(env, "window");
}

jstring
android_content_Context_AUDIO_SERVICE(JNIEnv *env, jobject obj)
{
  (void)obj;
  return (*env)->NewStringUTF(env, "audio");
}

jstring
android_content_Context_SENSOR_SERVICE(JNIEnv *env, jobject obj)
{
  (void)obj;
  return (*env)->NewStringUTF(env, "sensor");
}

jstring
android_content_Context_INPUT_METHOD_SERVICE(JNIEnv *env, jobject obj)
{
  (void)obj;
  return (*env)->NewStringUTF(env, "input_method");
}

jstring
android_content_Context_VIBRATOR_SERVICE(JNIEnv *env, jobject obj)
{
  (void)obj;
  return (*env)->NewStringUTF(env, "vibrator");
}

jstring
android_content_Context_CONNECTIVITY_SERVICE(JNIEnv *env, jobject obj)
{
  (void)obj;
  return (*env)->NewStringUTF(env, "connectivity");
}

jstring
android_content_Context_WIFI_SERVICE(JNIEnv *env, jobject obj)
{
  (void)obj;
  return (*env)->NewStringUTF(env, "wifi");
}

jstring
android_content_Context_ACTIVITY_SERVICE(JNIEnv *env, jobject obj)
{
  (void)obj;
  return (*env)->NewStringUTF(env, "activity");
}

jstring
android_content_Context_CLIPBOARD_SERVICE(JNIEnv *env, jobject obj)
{
  (void)obj;
  return (*env)->NewStringUTF(env, "clipboard");
}

/* ---- android.content.Context static String fields (service name keys) ----
 * Each corresponds to a Context.XYZ_SERVICE constant read via GetStaticObjectField.
 * Without these the bridge logs "FIXME: unimplemented symbol" and returns NULL,
 * causing getSystemService(null) which either NPEs or returns a broken stub. */
jstring
android_content_Context_LOCATION_SERVICE(JNIEnv *env, jobject obj)
{
  (void)obj;
  return (*env)->NewStringUTF(env, "location");
}

jstring
android_content_Context_ALARM_SERVICE(JNIEnv *env, jobject obj)
{
  (void)obj;
  return (*env)->NewStringUTF(env, "alarm");
}

jstring
android_content_Context_NOTIFICATION_SERVICE(JNIEnv *env, jobject obj)
{
  (void)obj;
  return (*env)->NewStringUTF(env, "notification");
}

jstring
android_content_Context_TELEPHONY_SERVICE(JNIEnv *env, jobject obj)
{
  (void)obj;
  return (*env)->NewStringUTF(env, "phone");
}

jstring
android_content_Context_DISPLAY_SERVICE(JNIEnv *env, jobject obj)
{
  (void)obj;
  return (*env)->NewStringUTF(env, "display");
}

jstring
android_content_Context_INPUT_SERVICE(JNIEnv *env, jobject obj)
{
  (void)obj;
  return (*env)->NewStringUTF(env, "input");
}

jstring
android_content_Context_NFC_SERVICE(JNIEnv *env, jobject obj)
{
  (void)obj;
  return (*env)->NewStringUTF(env, "nfc");
}

jstring
android_content_Context_BLUETOOTH_SERVICE(JNIEnv *env, jobject obj)
{
  (void)obj;
  return (*env)->NewStringUTF(env, "bluetooth");
}

/* ---- android.content.Intent static String fields (broadcast actions) ---- */
#define INTENT_ACTION(field, value)                                         \
  jstring android_content_Intent_##field(JNIEnv *env, jobject obj)          \
  {                                                                         \
    (void)obj;                                                              \
    return (*env)->NewStringUTF(env, value);                                \
  }
INTENT_ACTION(ACTION_BATTERY_CHANGED, "android.intent.action.BATTERY_CHANGED")
INTENT_ACTION(ACTION_BATTERY_LOW, "android.intent.action.BATTERY_LOW")
INTENT_ACTION(ACTION_BATTERY_OKAY, "android.intent.action.BATTERY_OKAY")
INTENT_ACTION(ACTION_POWER_CONNECTED, "android.intent.action.ACTION_POWER_CONNECTED")
INTENT_ACTION(ACTION_POWER_DISCONNECTED, "android.intent.action.ACTION_POWER_DISCONNECTED")
INTENT_ACTION(ACTION_SCREEN_ON, "android.intent.action.SCREEN_ON")
INTENT_ACTION(ACTION_SCREEN_OFF, "android.intent.action.SCREEN_OFF")
INTENT_ACTION(ACTION_USER_PRESENT, "android.intent.action.USER_PRESENT")
#undef INTENT_ACTION

jstring
android_content_Context_STORAGE_SERVICE(JNIEnv *env, jobject obj)
{
  (void)obj;
  return (*env)->NewStringUTF(env, "storage");
}

jstring
android_content_Context_STORAGE_STATS_SERVICE(JNIEnv *env, jobject obj)
{
  (void)obj;
  return (*env)->NewStringUTF(env, "storagestats");
}

jstring
android_content_Context_CAMERA_SERVICE(JNIEnv *env, jobject obj)
{
  (void)obj;
  return (*env)->NewStringUTF(env, "camera");
}

jstring
android_content_Context_ACCESSIBILITY_SERVICE(JNIEnv *env, jobject obj)
{
  (void)obj;
  return (*env)->NewStringUTF(env, "accessibility");
}

jstring
android_content_Context_KEYGUARD_SERVICE(JNIEnv *env, jobject obj)
{
  (void)obj;
  return (*env)->NewStringUTF(env, "keyguard");
}

jstring
android_content_Context_SEARCH_SERVICE(JNIEnv *env, jobject obj)
{
  (void)obj;
  return (*env)->NewStringUTF(env, "search");
}

jstring
android_content_Context_DOWNLOAD_SERVICE(JNIEnv *env, jobject obj)
{
  (void)obj;
  return (*env)->NewStringUTF(env, "download");
}

jstring
android_content_Context_UI_MODE_SERVICE(JNIEnv *env, jobject obj)
{
  (void)obj;
  return (*env)->NewStringUTF(env, "uimode");
}

/* ---- android.os.PowerManager static int constants ---- */

/* PowerManager.FULL_WAKE_LOCK = 26 (0x1a): keep screen/CPU on at full brightness. */
jint
android_os_PowerManager_FULL_WAKE_LOCK(JNIEnv *env, jobject obj)
{
  (void)env;
  (void)obj;
  return 26; /* PowerManager.FULL_WAKE_LOCK */
}

/* PowerManager.PARTIAL_WAKE_LOCK = 1: keep CPU on but allow screen to dim. */
jint
android_os_PowerManager_PARTIAL_WAKE_LOCK(JNIEnv *env, jobject obj)
{
  (void)env;
  (void)obj;
  return 1;
}

/* PowerManager.SCREEN_DIM_WAKE_LOCK = 6 (deprecated). */
jint
android_os_PowerManager_SCREEN_DIM_WAKE_LOCK(JNIEnv *env, jobject obj)
{
  (void)env;
  (void)obj;
  return 6;
}

/* PowerManager.SCREEN_BRIGHT_WAKE_LOCK = 10 (deprecated). */
jint
android_os_PowerManager_SCREEN_BRIGHT_WAKE_LOCK(JNIEnv *env, jobject obj)
{
  (void)env;
  (void)obj;
  return 10;
}

/* PowerManager.ON_AFTER_RELEASE = 0x20000000: flag to keep screen on briefly. */
jint
android_os_PowerManager_ON_AFTER_RELEASE(JNIEnv *env, jobject obj)
{
  (void)env;
  (void)obj;
  return 0x20000000;
}

/* PowerManager.newWakeLock(int levelAndFlags, String tag) → WakeLock stub.
 * Unity acquires "Unity-StartupWakeLock" to prevent the CPU going to sleep.
 * In headless emulation there is no real power management; return a stub that
 * absorbs acquire()/release()/setReferenceCounted() without crashing. */
jobject
android_os_PowerManager_newWakeLock(JNIEnv *env, jobject object, va_list args)
{
  (void)object;
  if (JVM_VA_HAS_ARGS(args)) {
    (void)va_arg(args, jint);    /* levelAndFlags */
    (void)va_arg(args, jstring); /* tag */
  }
  static jobject sv;
  return jvm_cached_object(env, &sv, "android/os/PowerManager$WakeLock");
}

/* ---- android.os.PowerManager$WakeLock methods ---- */
void android_os_PowerManager_WakeLock_acquire(JNIEnv *env, jobject obj, va_list args)          {
  (void)env;
  (void)obj;
  (void)args;
}
void android_os_PowerManager_WakeLock_release(JNIEnv *env, jobject obj, va_list args)          {
  (void)env;
  (void)obj;
  (void)args;
}
void android_os_PowerManager_WakeLock_setReferenceCounted(JNIEnv *env, jobject obj, va_list a) {
  (void)env;
  (void)obj;
  (void)a;
}
jboolean android_os_PowerManager_WakeLock_isHeld(JNIEnv *env, jobject obj, va_list args)       {
  (void)env;
  (void)obj;
  (void)args;
  return 0;
}

/* ---- android.content.pm.PackageManager static int constants ---- */

/* PackageManager.PERMISSION_GRANTED = 0 */
jint
android_content_pm_PackageManager_PERMISSION_GRANTED(JNIEnv *env, jobject obj)
{
  (void)env;
  (void)obj;
  return 0;
}

/* PackageManager.PERMISSION_DENIED = -1 */
jint
android_content_pm_PackageManager_PERMISSION_DENIED(JNIEnv *env, jobject obj)
{
  (void)env;
  (void)obj;
  return -1;
}

/* Context.checkCallingOrSelfPermission(String permission) → PERMISSION_GRANTED.
 * In headless emulation all permissions are granted; returning 0 lets the engine
 * proceed without triggering permission-denied error paths. */
jint
android_content_Context_checkCallingOrSelfPermission(JNIEnv *env, jobject obj, va_list args)
{
  (void)env;
  (void)obj;
  (void)args;
  return 0; /* PERMISSION_GRANTED */
}

jint
android_content_Context_checkPermission(JNIEnv *env, jobject obj, va_list args)
{
  (void)env;
  (void)obj;
  (void)args;
  return 0; /* PERMISSION_GRANTED */
}

jint
android_content_Context_checkSelfPermission(JNIEnv *env, jobject obj, va_list args)
{
  (void)env;
  (void)obj;
  (void)args;
  return 0; /* PERMISSION_GRANTED */
}

/* ---- android.app.Activity / java.lang.Object / java.lang.Class aliases ----
 * The JVM bridge resolves method symbols by prepending the runtime class name.
 * Activity extends Context, so getPackageName/getSystemService are inherited;
 * the bridge looks them up as android_app_Activity_* (and as the Object/Class
 * fallbacks when the class hierarchy isn't fully modelled).  Forward each alias
 * to the canonical android_content_Context_* implementation. */

jstring android_app_Activity_getPackageName(JNIEnv *env, jobject obj, va_list args)
{
  return android_content_Context_getPackageName(env, obj, args);
}
jstring java_lang_Object_getPackageName(JNIEnv *env, jobject obj, va_list args)
{
  return android_content_Context_getPackageName(env, obj, args);
}
jstring java_lang_Class_getPackageName(JNIEnv *env, jobject obj, va_list args)
{
  return android_content_Context_getPackageName(env, obj, args);
}

jobject android_app_Activity_getSystemService(JNIEnv *env, jobject obj, va_list args)
{
  return android_content_Context_getSystemService(env, obj, args);
}
jobject java_lang_Object_getSystemService(JNIEnv *env, jobject obj, va_list args)
{
  return android_content_Context_getSystemService(env, obj, args);
}
jobject java_lang_Class_getSystemService(JNIEnv *env, jobject obj, va_list args)
{
  return android_content_Context_getSystemService(env, obj, args);
}

/* getResources() is inherited the same way.  Without these aliases the dex
 * bytecode's `Landroid/app/Activity;->getResources()` resolved to nothing and
 * handed back null, so GameActivity.AndroidThunkJava_GetDeviceOrientation threw
 * an NPE on Resources.getConfiguration and the engine lost its orientation. */
jobject android_app_Activity_getResources(JNIEnv *env, jobject obj, va_list args)
{
  return android_content_Context_getResources(env, obj, args);
}
jobject java_lang_Object_getResources(JNIEnv *env, jobject obj, va_list args)
{
  return android_content_Context_getResources(env, obj, args);
}
jobject java_lang_Class_getResources(JNIEnv *env, jobject obj, va_list args)
{
  return android_content_Context_getResources(env, obj, args);
}

/* …and so is getAssets(): the call site names Activity or NativeActivity. */
jobject android_app_Activity_getAssets(JNIEnv *env, jobject obj, va_list args)
{
  return android_content_Context_getAssets(env, obj, args);
}
jobject java_lang_Object_getAssets(JNIEnv *env, jobject obj, va_list args)
{
  return android_content_Context_getAssets(env, obj, args);
}
jobject java_lang_Class_getAssets(JNIEnv *env, jobject obj, va_list args)
{
  return android_content_Context_getAssets(env, obj, args);
}

/* Context.registerReceiver(BroadcastReceiver, IntentFilter[, …]) → null.
 * UE's Volume/Battery/HeadsetReceiver.startReceiver calls this; without a
 * stub the dvm path reports an unresolved method.  Returning null matches
 * "no sticky broadcast" and is enough for those receivers to finish.
 * A null receiver is tolerated: startReceiver may be invoked before the
 * platform Activity binding is visible to the caller. */
jobject
android_content_Context_registerReceiver(JNIEnv *env, jobject object, va_list args)
{
  if (!env || !object) return NULL;
  jobject receiver = va_arg(args, jobject);
  jobject filter = va_arg(args, jobject);
  /* The VM's registry answers with the sticky broadcast a device holds for the filter
   * (battery, USB state) and null for one it holds none for. */
  return dvm_jni_register_receiver(env, receiver, filter);
}
jobject android_app_Activity_registerReceiver(JNIEnv *env, jobject obj, va_list args)
{
  return android_content_Context_registerReceiver(env, obj, args);
}
jobject java_lang_Object_registerReceiver(JNIEnv *env, jobject obj, va_list args)
{
  return android_content_Context_registerReceiver(env, obj, args);
}
jobject java_lang_Class_registerReceiver(JNIEnv *env, jobject obj, va_list args)
{
  return android_content_Context_registerReceiver(env, obj, args);
}

jobject android_content_Context_getDir(JNIEnv *env, jobject obj, va_list args);
jobject android_app_Activity_getDir(JNIEnv *env, jobject obj, va_list args)
{
  return android_content_Context_getDir(env, obj, args);
}
jobject com_unity3d_player_UnityPlayer_getDir(JNIEnv *env, jobject obj, va_list args)
{
  return android_content_Context_getDir(env, obj, args);
}
jobject java_lang_Object_getDir(JNIEnv *env, jobject obj, va_list args)
{
  return android_content_Context_getDir(env, obj, args);
}
jobject java_lang_Class_getDir(JNIEnv *env, jobject obj, va_list args)
{
  return android_content_Context_getDir(env, obj, args);
}

jobject java_lang_Class_getClassLoader(JNIEnv *env, jobject object);
jobject android_content_Context_getClassLoader(JNIEnv *env, jobject obj, va_list args)
{
  (void)args;
  return java_lang_Class_getClassLoader(env, obj);
}
jobject android_app_Activity_getClassLoader(JNIEnv *env, jobject obj, va_list args)
{
  (void)args;
  return java_lang_Class_getClassLoader(env, obj);
}
jobject com_unity3d_player_UnityPlayer_getClassLoader(JNIEnv *env, jobject obj, va_list args)
{
  (void)args;
  return java_lang_Class_getClassLoader(env, obj);
}

/* ActivityManager.MemoryInfo.lowMemory — public boolean field read by Unity to
 * decide whether to trigger aggressive GC.  In headless emulation report false
 * so the engine takes its normal (non-low-memory) code path. */
jboolean android_app_ActivityManager_MemoryInfo_lowMemory(JNIEnv *env, jobject obj)
{
  (void)env;
  (void)obj;
  return 0;
}
jboolean java_lang_Object_lowMemory(JNIEnv *env, jobject obj)
{
  (void)env;
  (void)obj;
  return 0;
}
jboolean java_lang_Class_lowMemory(JNIEnv *env, jobject obj)
{
  (void)env;
  (void)obj;
  return 0;
}

/* ActivityManager.getMemoryInfo(ActivityManager.MemoryInfo outInfo) — void method.
 * Unity queries this to size Dynamic Heap / trim caches.  Profile comes from
 * arm_exec.h (LUNARIA_MEM_TOTAL_MB default 6144 = 6 GiB phone-class), kept in
 * sync with synthetic /proc/meminfo — never the host sysinfo().
 *
 * Field IDs are looked up once and cached. */
void
android_app_ActivityManager_getMemoryInfo(JNIEnv *env, jobject obj, va_list args)
{
  (void)obj;

  jobject out_info = NULL;
  if (JVM_VA_HAS_ARGS(args))
    out_info = va_arg(args, jobject);
  if (!out_info)
    return;

  jlong total_bytes = (jlong)lunaria_mem_total_bytes();
  jlong avail_bytes = (jlong)lunaria_mem_avail_bytes();
  jlong threshold   = (jlong)lunaria_mem_threshold_bytes();
  jboolean low = (avail_bytes < threshold) ? JNI_TRUE : JNI_FALSE;

  static jfieldID fid_avail   = NULL;
  static jfieldID fid_total   = NULL;
  static jfieldID fid_low     = NULL;
  static jfieldID fid_thresh  = NULL;
  static int logged = 0;

  if (!fid_avail) {
    jclass cls = (*env)->FindClass(env, "android/app/ActivityManager$MemoryInfo");
    if (!cls) return;
    fid_avail  = (*env)->GetFieldID(env, cls, "availMem",  "J");
    fid_total  = (*env)->GetFieldID(env, cls, "totalMem",  "J");
    fid_low    = (*env)->GetFieldID(env, cls, "lowMemory", "Z");
    fid_thresh = (*env)->GetFieldID(env, cls, "threshold", "J");
    if (!fid_avail || !fid_total || !fid_low || !fid_thresh) return;
  }

  if (!logged) {
    logged = 1;
    fprintf(stderr, "[mem] getMemoryInfo total=%ldMB avail=%ldMB threshold=%ldMB "
                    "(LUNARIA_MEM_TOTAL_MB / LUNARIA_MEM_AVAIL_MB)\n",
            (long)(total_bytes >> 20), (long)(avail_bytes >> 20),
            (long)(threshold >> 20));
  }

  (*env)->SetLongField   (env, out_info, fid_avail,  avail_bytes);
  (*env)->SetLongField   (env, out_info, fid_total,  total_bytes);
  (*env)->SetBooleanField(env, out_info, fid_low,    low);
  (*env)->SetLongField   (env, out_info, fid_thresh, threshold);
}

/* Bridge alias: the JVM bridge resolves by prepending the runtime class name.
 * When the receiver is typed as Object or Class (base of the hierarchy) the
 * bridge looks up java_lang_Object_getMemoryInfo / java_lang_Class_getMemoryInfo
 * before the concrete android_app_ActivityManager_* name. */
void java_lang_Object_getMemoryInfo(JNIEnv *env, jobject obj, va_list args)
{
  android_app_ActivityManager_getMemoryInfo(env, obj, args);
}
void java_lang_Class_getMemoryInfo(JNIEnv *env, jobject obj, va_list args)
{
  android_app_ActivityManager_getMemoryInfo(env, obj, args);
}

/* java.lang.StringBuilder is implemented in libjvm.so (jvm.c) so that
 * luna_os_library_symbol(NULL, …) always resolves within the same DSO. */

/* ---- android.content.pm.ActivityInfo screen orientation constants ---- */
/* Android SDK values: UNSPECIFIED=-1 LANDSCAPE=0 PORTRAIT=1 REVERSE_LANDSCAPE=8
 * REVERSE_PORTRAIT=9 FULL_SENSOR=10 */
#define DEF_ORIENT(name, val) \
   jint android_content_pm_ActivityInfo_##name(JNIEnv *e, jobject o) \
   { (void)e; (void)o; return (val); } \
   jint java_lang_Object_##name(JNIEnv *e, jobject o) \
   { (void)e; (void)o; return (val); } \
   jint java_lang_Class_##name(JNIEnv *e, jobject o) \
   { (void)e; (void)o; return (val); }

DEF_ORIENT(SCREEN_ORIENTATION_UNSPECIFIED,     -1)
DEF_ORIENT(SCREEN_ORIENTATION_LANDSCAPE,        0)
DEF_ORIENT(SCREEN_ORIENTATION_PORTRAIT,         1)
DEF_ORIENT(SCREEN_ORIENTATION_USER,             2)
DEF_ORIENT(SCREEN_ORIENTATION_BEHIND,           3)
DEF_ORIENT(SCREEN_ORIENTATION_SENSOR,           4)
DEF_ORIENT(SCREEN_ORIENTATION_NOSENSOR,         5)
DEF_ORIENT(SCREEN_ORIENTATION_SENSOR_LANDSCAPE, 6)
DEF_ORIENT(SCREEN_ORIENTATION_SENSOR_PORTRAIT,  7)
DEF_ORIENT(SCREEN_ORIENTATION_REVERSE_LANDSCAPE, 8)
DEF_ORIENT(SCREEN_ORIENTATION_REVERSE_PORTRAIT,  9)
DEF_ORIENT(SCREEN_ORIENTATION_FULL_SENSOR,      10)
DEF_ORIENT(SCREEN_ORIENTATION_USER_LANDSCAPE,   11)
DEF_ORIENT(SCREEN_ORIENTATION_USER_PORTRAIT,    12)
DEF_ORIENT(SCREEN_ORIENTATION_FULL_USER,        13)
DEF_ORIENT(SCREEN_ORIENTATION_LOCKED,           14)
#undef DEF_ORIENT

/* Activity orientation is process-local Android framework state.  Seed each
 * Activity from its manifest value, then preserve setRequestedOrientation()
 * calls instead of returning a title-specific constant. */
#define JNI_ACTIVITY_MAX 65536u
static int16_t g_activity_orientation[JNI_ACTIVITY_MAX];
static bool g_activity_orientation_initialized;

static jint
activity_manifest_orientation(void)
{
  const char *value = getenv("ANDROID_SCREEN_ORIENTATION");
  if (value && *value)
    return (jint)strtol(value, NULL, 10);
  return arm_exec_fb_width() >= arm_exec_fb_height()
         ? 0 /* SCREEN_ORIENTATION_LANDSCAPE */
         : 1 /* SCREEN_ORIENTATION_PORTRAIT */;
}

static void
activity_orientation_init(void)
{
  if (g_activity_orientation_initialized)
    return;
  for (size_t i = 0; i < JNI_ACTIVITY_MAX; ++i)
    g_activity_orientation[i] = INT16_MIN;
  g_activity_orientation_initialized = true;
}

/* A device turns its display when an app locks the orientation; a desktop
 * window does not, so the app would keep a portrait surface it has just asked
 * to leave (Gakumas switches to landscape for its download screen and shows
 * black until the surface changes shape).  Reshape the window instead and let
 * the usual surface-changed path tell the app. */
static void
activity_follow_orientation(jint orientation)
{
  const bool landscape = orientation == 0 || orientation == 6 ||
                         orientation == 8 || orientation == 11;
  const bool portrait = orientation == 1 || orientation == 7 ||
                        orientation == 9 || orientation == 12;
  const int w = arm_exec_fb_width(), h = arm_exec_fb_height();
  if (w <= 0 || h <= 0 || !((landscape && w < h) || (portrait && w > h)))
    return;
  int nw = h, nh = w;
  fprintf(stderr, "[display] requested orientation %d: window %dx%d -> %dx%d\n",
          (int)orientation, w, h, nw, nh);
  arm_exec_request_view_resize(nw, nh);
}

void
lunaria_activity_apply_orientation(int orientation)
{
  activity_follow_orientation((jint)orientation);
}

static void
activity_set_requested_orientation(jobject activity, jint orientation)
{
  activity_orientation_init();
  const uintptr_t index = (uintptr_t)activity;
  if (index < JNI_ACTIVITY_MAX)
    g_activity_orientation[index] = (int16_t)orientation;
  activity_follow_orientation(orientation);
}

static jint
activity_get_requested_orientation(jobject activity)
{
  activity_orientation_init();
  const uintptr_t index = (uintptr_t)activity;
  jint orientation = activity_manifest_orientation();
  if (index < JNI_ACTIVITY_MAX && g_activity_orientation[index] != INT16_MIN)
    orientation = g_activity_orientation[index];
  return orientation;
}

void android_app_Activity_setRequestedOrientation(JNIEnv *e, jobject o, va_list a)
{
  /* The Java implementation also requests the display change. Keeping only
   * the legacy cache makes a native request invisible to WindowManager. */
  if (dvm_jni_mode() != DVM_JNI_OFF) {
    jvalue out = {0};
    va_list copy;
    va_copy(copy, a);
    bool handled = dvm_jni_invoke(e, "android/app/Activity", "setRequestedOrientation",
                                  "(I)V", o, false, &copy, NULL, &out);
    va_end(copy);
    if (handled) return;
  }
  activity_set_requested_orientation(o, va_arg(a, jint));
}
void java_lang_Object_setRequestedOrientation(JNIEnv *e, jobject o, va_list a)
{
  android_app_Activity_setRequestedOrientation(e, o, a);
}
void java_lang_Class_setRequestedOrientation(JNIEnv *e, jobject o, va_list a)
{
  android_app_Activity_setRequestedOrientation(e, o, a);
}

jint android_app_Activity_getRequestedOrientation(JNIEnv *e, jobject o, va_list a)
{
  (void)a;
  if (dvm_jni_mode() != DVM_JNI_OFF) {
    jvalue out = {0};
    if (dvm_jni_invoke(e, "android/app/Activity", "getRequestedOrientation",
                       "()I", o, false, NULL, NULL, &out)) return out.i;
  }
  return activity_get_requested_orientation(o);
}
jint java_lang_Object_getRequestedOrientation(JNIEnv *e, jobject o, va_list a)
{
  return android_app_Activity_getRequestedOrientation(e, o, a);
}
jint java_lang_Class_getRequestedOrientation(JNIEnv *e, jobject o, va_list a)
{
  return android_app_Activity_getRequestedOrientation(e, o, a);
}

/* ---- android.os.Build string fields ---- */
jstring android_os_Build_DEVICE(JNIEnv *e, jobject o)
{
  (void)o;
  return (*e)->NewStringUTF(e, lunaria_android_property("ro.product.device"));
}
jstring java_lang_Object_DEVICE(JNIEnv *e, jobject o)
{
  return android_os_Build_DEVICE(e, o);
}
jstring java_lang_Class_DEVICE(JNIEnv *e, jobject o)
{
  return android_os_Build_DEVICE(e, o);
}

jstring android_os_Build_DISPLAY(JNIEnv *e, jobject o)
{
  (void)o;
  return (*e)->NewStringUTF(e, lunaria_android_property("ro.build.display.id"));
}
jstring java_lang_Object_DISPLAY(JNIEnv *e, jobject o)
{
  return android_os_Build_DISPLAY(e, o);
}
jstring java_lang_Class_DISPLAY(JNIEnv *e, jobject o)
{
  return android_os_Build_DISPLAY(e, o);
}

jstring android_os_Build_HARDWARE(JNIEnv *e, jobject o)
{
  (void)o;
  return (*e)->NewStringUTF(e, lunaria_android_property("ro.hardware"));
}
jstring java_lang_Object_HARDWARE(JNIEnv *e, jobject o)
{
  return android_os_Build_HARDWARE(e, o);
}
jstring java_lang_Class_HARDWARE(JNIEnv *e, jobject o)
{
  return android_os_Build_HARDWARE(e, o);
}

jstring android_os_Build_SERIAL(JNIEnv *e, jobject o)
{
  (void)o;
  return (*e)->NewStringUTF(e, lunaria_android_property("ro.serialno"));
}
jstring java_lang_Object_SERIAL(JNIEnv *e, jobject o)
{
  return android_os_Build_SERIAL(e, o);
}
jstring java_lang_Class_SERIAL(JNIEnv *e, jobject o)
{
  return android_os_Build_SERIAL(e, o);
}

/* ---- android.provider.Settings.Secure ---- */
/* ANDROID_ID: the constant string key "android_id", not the value itself */
jstring android_provider_Settings_Secure_ANDROID_ID(JNIEnv *e, jobject o)
{
  (void)o;
  return (*e)->NewStringUTF(e, "android_id");
}
jstring java_lang_Object_ANDROID_ID(JNIEnv *e, jobject o)
{
  return android_provider_Settings_Secure_ANDROID_ID(e, o);
}
jstring java_lang_Class_ANDROID_ID(JNIEnv *e, jobject o)
{
  return android_provider_Settings_Secure_ANDROID_ID(e, o);
}

/* ---- String constants of the framework classes native code reads ----
 * Each is the compile-time constant of the AOSP class; native code that
 * reads it through GetStaticObjectField gets the same text a device gives. */
#define STRING_CONSTANT(symbol, value)                                      \
  jstring symbol(JNIEnv *env, jobject obj)                                  \
  {                                                                         \
    (void)obj;                                                              \
    return (*env)->NewStringUTF(env, value);                                \
  }
STRING_CONSTANT(android_provider_Settings_Global_ADB_ENABLED, "adb_enabled")
STRING_CONSTANT(android_provider_Settings_Global_BOOT_COUNT, "boot_count")
STRING_CONSTANT(android_provider_Settings_Global_DEVELOPMENT_SETTINGS_ENABLED, "development_settings_enabled")
STRING_CONSTANT(android_provider_Settings_Global_DEVICE_PROVISIONED, "device_provisioned")
STRING_CONSTANT(android_content_Context_APP_OPS_SERVICE, "appops")
STRING_CONSTANT(android_content_Context_BATTERY_SERVICE, "batterymanager")
STRING_CONSTANT(android_os_BatteryManager_EXTRA_HEALTH, "health")
STRING_CONSTANT(android_os_BatteryManager_EXTRA_LEVEL, "level")
STRING_CONSTANT(android_os_BatteryManager_EXTRA_PLUGGED, "plugged")
STRING_CONSTANT(android_os_BatteryManager_EXTRA_PRESENT, "present")
STRING_CONSTANT(android_os_BatteryManager_EXTRA_SCALE, "scale")
STRING_CONSTANT(android_os_BatteryManager_EXTRA_STATUS, "status")
STRING_CONSTANT(android_content_pm_PackageManager_FEATURE_RAM_NORMAL, "android.hardware.ram.normal")
STRING_CONSTANT(android_content_pm_PackageManager_FEATURE_VERIFIED_BOOT, "android.software.verified_boot")
STRING_CONSTANT(android_security_keystore_KeyProperties_KEY_ALGORITHM_EC, "EC")
STRING_CONSTANT(android_security_keystore_KeyProperties_KEY_ALGORITHM_RSA, "RSA")
STRING_CONSTANT(android_security_keystore_KeyProperties_KEY_ALGORITHM_AES, "AES")
STRING_CONSTANT(android_security_keystore_KeyProperties_KEY_ALGORITHM_HMAC_SHA1, "HmacSHA1")
STRING_CONSTANT(android_security_keystore_KeyProperties_KEY_ALGORITHM_HMAC_SHA224, "HmacSHA224")
STRING_CONSTANT(android_security_keystore_KeyProperties_KEY_ALGORITHM_HMAC_SHA256, "HmacSHA256")
STRING_CONSTANT(android_security_keystore_KeyProperties_KEY_ALGORITHM_HMAC_SHA384, "HmacSHA384")
STRING_CONSTANT(android_security_keystore_KeyProperties_KEY_ALGORITHM_HMAC_SHA512, "HmacSHA512")
STRING_CONSTANT(android_security_keystore_KeyProperties_DIGEST_NONE, "NONE")
STRING_CONSTANT(android_security_keystore_KeyProperties_DIGEST_MD5, "MD5")
STRING_CONSTANT(android_security_keystore_KeyProperties_DIGEST_SHA1, "SHA-1")
STRING_CONSTANT(android_security_keystore_KeyProperties_DIGEST_SHA224, "SHA-224")
STRING_CONSTANT(android_security_keystore_KeyProperties_DIGEST_SHA256, "SHA-256")
STRING_CONSTANT(android_security_keystore_KeyProperties_DIGEST_SHA384, "SHA-384")
STRING_CONSTANT(android_security_keystore_KeyProperties_DIGEST_SHA512, "SHA-512")
STRING_CONSTANT(android_security_keystore_KeyProperties_BLOCK_MODE_ECB, "ECB")
STRING_CONSTANT(android_security_keystore_KeyProperties_BLOCK_MODE_CBC, "CBC")
STRING_CONSTANT(android_security_keystore_KeyProperties_BLOCK_MODE_CTR, "CTR")
STRING_CONSTANT(android_security_keystore_KeyProperties_BLOCK_MODE_GCM, "GCM")
STRING_CONSTANT(android_security_keystore_KeyProperties_ENCRYPTION_PADDING_NONE, "NoPadding")
STRING_CONSTANT(android_security_keystore_KeyProperties_ENCRYPTION_PADDING_PKCS7, "PKCS7Padding")
STRING_CONSTANT(android_security_keystore_KeyProperties_ENCRYPTION_PADDING_RSA_PKCS1, "PKCS1Padding")
STRING_CONSTANT(android_security_keystore_KeyProperties_ENCRYPTION_PADDING_RSA_OAEP, "OAEPPadding")
STRING_CONSTANT(android_security_keystore_KeyProperties_SIGNATURE_PADDING_RSA_PKCS1, "PKCS1")
STRING_CONSTANT(android_security_keystore_KeyProperties_SIGNATURE_PADDING_RSA_PSS, "PSS")
#undef STRING_CONSTANT

/* Settings.Secure.getString(ContentResolver cr, String name). */
jstring
android_provider_Settings_Secure_getString(JNIEnv *e, jobject o, va_list a)
{
  (void)o;
  if (!JVM_VA_HAS_ARGS(a)) return NULL;
  (void)va_arg(a, jobject);
  jstring key = va_arg(a, jstring);
  if (!key) return NULL;
  const char *name = (*e)->GetStringUTFChars(e, key, NULL);
  const char *value = lunaria_android_setting("secure", name);
  if (name) (*e)->ReleaseStringUTFChars(e, key, name);
  return value ? (*e)->NewStringUTF(e, value) : NULL;
}

/* ---- android.telephony.TelephonyManager ---- */
jstring
android_telephony_TelephonyManager_getDeviceId(JNIEnv *e, jobject o, va_list a)
{
  (void)o;
  (void)a;
  return (*e)->NewStringUTF(e, "000000000000000");
}
jstring java_lang_Object_getDeviceId(JNIEnv *e, jobject o, va_list a)
{
  return android_telephony_TelephonyManager_getDeviceId(e, o, a);
}
jstring java_lang_Class_getDeviceId(JNIEnv *e, jobject o, va_list a)
{
  return android_telephony_TelephonyManager_getDeviceId(e, o, a);
}

/* Context.getAttributionTag() — API 30+.  Play services reflects for it and
 * calls straight through when the platform level says it exists, so an
 * emulator reporting API 30+ has to answer.  null is what a context with no
 * attribution tag returns, which is every context unless the app sets one. */
jstring
android_content_Context_getAttributionTag(JNIEnv *env, jobject object, va_list args)
{
  (void)env;
  (void)object;
  (void)args;
  return NULL;
}
jstring java_lang_Object_getAttributionTag(JNIEnv *e, jobject o, va_list a)
{
  return android_content_Context_getAttributionTag(e, o, a);
}
jstring java_lang_Class_getAttributionTag(JNIEnv *e, jobject o, va_list a)
{
  return android_content_Context_getAttributionTag(e, o, a);
}
jstring android_app_Activity_getAttributionTag(JNIEnv *e, jobject o, va_list a)
{
  return android_content_Context_getAttributionTag(e, o, a);
}

/* ---- android.content.Context.getContentResolver() → stub ---- */
jobject
android_content_Context_getContentResolver(JNIEnv *e, jobject o, va_list a)
{
  (void)a;
  static jobject sv;
  return jvm_cached_object(e, &sv, "android/content/ContentResolver");
}
jobject java_lang_Object_getContentResolver(JNIEnv *e, jobject o, va_list a)
{
  return android_content_Context_getContentResolver(e, o, a);
}
jobject java_lang_Class_getContentResolver(JNIEnv *e, jobject o, va_list a)
{
  return android_content_Context_getContentResolver(e, o, a);
}

/* ---- android.hardware.display.DisplayManager.getDisplay(int) → stub ---- */
jobject
android_hardware_display_DisplayManager_getDisplay(JNIEnv *e, jobject o, va_list a)
{
  (void)a;
  static jobject sv;
  return jvm_cached_object(e, &sv, "android/view/Display");
}
jobject java_lang_Object_getDisplay(JNIEnv *e, jobject o, va_list a)
{
  return android_hardware_display_DisplayManager_getDisplay(e, o, a);
}
jobject java_lang_Class_getDisplay(JNIEnv *e, jobject o, va_list a)
{
  return android_hardware_display_DisplayManager_getDisplay(e, o, a);
}

/* Activity.getWindowManager() → WindowManager stub.
 * UE's AndroidThunkJava_GetDeviceOrientation does:
 *   getWindowManager().getDefaultDisplay().getRotation()
 * (not getSystemService — that path is a red herring). */
jobject
android_app_Activity_getWindowManager(JNIEnv *env, jobject object, va_list args)
{
  assert(env && object);
  (void)args;
  static jobject sv;
  return jvm_cached_object(env, &sv, "android/view/WindowManager");
}
jobject java_lang_Object_getWindowManager(JNIEnv *env, jobject obj, va_list args)
{
  return android_app_Activity_getWindowManager(env, obj, args);
}
jobject java_lang_Class_getWindowManager(JNIEnv *env, jobject obj, va_list args)
{
  return android_app_Activity_getWindowManager(env, obj, args);
}
jobject com_epicgames_ue4_GameActivity_getWindowManager(JNIEnv *env, jobject obj, va_list args)
{
  return android_app_Activity_getWindowManager(env, obj, args);
}

/* Activity.getWindow() → Window stub.
 * AndroidThunkJava_KeepScreenOn does runOnUiThread(() -> getWindow().addFlags/
 * clearFlags(FLAG_KEEP_SCREEN_ON)).  Without a Window the dex path NPEs inside
 * the anonymous Runnable and again in the thunk itself. */
jobject
android_app_Activity_getWindow(JNIEnv *env, jobject object, va_list args)
{
  assert(env && object);
  (void)args;
  static jobject sv;
  return jvm_cached_object(env, &sv, "android/view/Window");
}
jobject java_lang_Object_getWindow(JNIEnv *env, jobject obj, va_list args)
{
  return android_app_Activity_getWindow(env, obj, args);
}
jobject java_lang_Class_getWindow(JNIEnv *env, jobject obj, va_list args)
{
  return android_app_Activity_getWindow(env, obj, args);
}
jobject com_epicgames_ue4_GameActivity_getWindow(JNIEnv *env, jobject obj, va_list args)
{
  return android_app_Activity_getWindow(env, obj, args);
}

/* Window.addFlags / clearFlags — KeepScreenOn only; no host window attrs. */
#define DEF_WINDOW_FLAGS(name) \
   void android_view_Window_##name(JNIEnv *e, jobject o, va_list a) \
   { (void)e; (void)o; (void)a; } \
   void java_lang_Object_##name(JNIEnv *e, jobject o, va_list a) \
   { (void)e; (void)o; (void)a; } \
   void java_lang_Class_##name(JNIEnv *e, jobject o, va_list a) \
   { (void)e; (void)o; (void)a; } \
   void android_view_PhoneWindow_##name(JNIEnv *e, jobject o, va_list a) \
   { (void)e; (void)o; (void)a; }
DEF_WINDOW_FLAGS(addFlags)
DEF_WINDOW_FLAGS(clearFlags)
#undef DEF_WINDOW_FLAGS

/* WindowManager.getDefaultDisplay() — UE's AndroidThunkJava_GetDeviceOrientation
 * does getWindowManager().getDefaultDisplay().getRotation().  Without
 * this the dex path NPEs every frame after the first draw. */
jobject
android_view_WindowManager_getDefaultDisplay(JNIEnv *e, jobject o, va_list a)
{
  (void)o;
  (void)a;
  return android_hardware_display_DisplayManager_getDisplay(e, o, a);
}
jobject java_lang_Object_getDefaultDisplay(JNIEnv *e, jobject o, va_list a)
{
  return android_view_WindowManager_getDefaultDisplay(e, o, a);
}
jobject java_lang_Class_getDefaultDisplay(JNIEnv *e, jobject o, va_list a)
{
  return android_view_WindowManager_getDefaultDisplay(e, o, a);
}
jobject android_view_WindowManagerImpl_getDefaultDisplay(JNIEnv *e, jobject o, va_list a)
{
  return android_view_WindowManager_getDefaultDisplay(e, o, a);
}

/* ---- android.Manifest.permission.READ_PHONE_STATE ---- */
jstring android_Manifest_permission_READ_PHONE_STATE(JNIEnv *e, jobject o)
{
  (void)o;
  return (*e)->NewStringUTF(e, "android.permission.READ_PHONE_STATE");
}
jstring java_lang_Object_READ_PHONE_STATE(JNIEnv *e, jobject o)
{
  return android_Manifest_permission_READ_PHONE_STATE(e, o);
}
jstring java_lang_Class_READ_PHONE_STATE(JNIEnv *e, jobject o)
{
  return android_Manifest_permission_READ_PHONE_STATE(e, o);
}

/* Activity.isFinishing() — Netmarble cancelNotification / checkActivity.
 * Without a host stub the DVM reports a miss and treats the call as falsey
 * only by accident; return JNI_FALSE so the activity looks alive. */
jboolean android_app_Activity_isFinishing(JNIEnv *e, jobject o, va_list a)
{
  (void)e;
  (void)o;
  (void)a;
  return JNI_FALSE;
}
jboolean com_epicgames_ue4_GameActivity_isFinishing(JNIEnv *e, jobject o, va_list a)
{
  (void)e;
  (void)o;
  (void)a;
  return JNI_FALSE;
}
jboolean java_lang_Object_isFinishing(JNIEnv *e, jobject o, va_list a)
{
  (void)e;
  (void)o;
  (void)a;
  return JNI_FALSE;
}

/* The process Application has its own identity and lifetime. Returning the
 * Activity breaks plugins that cast the application context to Application
 * to register lifecycle callbacks (including DFU's pointer capture helper). */
static jobject lunaria_application_context(JNIEnv *e)
{
  /* With a Dalvik VM the process Application is the one ActivityThread bound: the
   * object whose base Context is attached.  A fresh android.app.Application has none. */
  jobject bound = dvm_jni_process_application(e);
  if (bound) return bound;
  static jobject application;
  return jvm_cached_object(e, &application, "android/app/Application");
}
jobject android_content_Context_getApplicationContext(JNIEnv *e, jobject o, va_list a)
{
  (void)o;
  (void)a;
  return lunaria_application_context(e);
}
jobject android_app_Activity_getApplicationContext(JNIEnv *e, jobject o, va_list a)
{
  return android_content_Context_getApplicationContext(e, o, a);
}
jobject com_epicgames_ue4_GameActivity_getApplicationContext(JNIEnv *e, jobject o, va_list a)
{
  return android_content_Context_getApplicationContext(e, o, a);
}
jobject java_lang_Object_getApplicationContext(JNIEnv *e, jobject o, va_list a)
{
  return android_content_Context_getApplicationContext(e, o, a);
}

/* GameActivity.AndroidThunkJava_GetAndroidId() — UE FAndroidMisc::GetDeviceId.
 * Blade & Soul CDN URL (CBCdnConfigManager::SetConfingURL) appends this; without
 * a host stub CallObjectMethod returns null and the request path can stall
 * before curl ever calls getaddrinfo. */
jstring
com_epicgames_ue4_GameActivity_AndroidThunkJava_GetAndroidId(JNIEnv *e, jobject o, va_list a)
{
  (void)o;
  (void)a;
  return (*e)->NewStringUTF(e, lunaria_android_setting("secure", "android_id"));
}
jstring java_lang_Object_AndroidThunkJava_GetAndroidId(JNIEnv *e, jobject o, va_list a)
{
  return com_epicgames_ue4_GameActivity_AndroidThunkJava_GetAndroidId(e, o, a);
}

/* GameActivity.AndroidThunkJava_GetNetworkConnectionType() — UE ENetworkConnectionType.
 * WiFi=3 (None=0, Airplane=1, Cell=2, WiFi=3).  Dex bytecode walks
 * ConnectivityManager; both paths reflect the current guest network state. */
jint
com_epicgames_ue4_GameActivity_AndroidThunkJava_GetNetworkConnectionType(JNIEnv *e, jobject o, va_list a)
{
  (void)e;
  (void)o;
  (void)a;
  return arm_exec_network_enabled() ? 3 : 0;
}
jint java_lang_Object_AndroidThunkJava_GetNetworkConnectionType(JNIEnv *e, jobject o, va_list a)
{
  return com_epicgames_ue4_GameActivity_AndroidThunkJava_GetNetworkConnectionType(e, o, a);
}

/* ConnectivityManager / NetworkInfo — used if dex GetNetworkConnectionType runs. */
jobject
android_net_ConnectivityManager_getActiveNetworkInfo(JNIEnv *e, jobject o, va_list a)
{
  (void)o;
  (void)a;
  if (!arm_exec_network_enabled()) return NULL;
  static jobject sv;
  return jvm_cached_object(e, &sv, "android/net/NetworkInfo");
}
jobject java_lang_Object_getActiveNetworkInfo(JNIEnv *e, jobject o, va_list a)
{
  return android_net_ConnectivityManager_getActiveNetworkInfo(e, o, a);
}
jobject java_lang_Class_getActiveNetworkInfo(JNIEnv *e, jobject o, va_list a)
{
  return android_net_ConnectivityManager_getActiveNetworkInfo(e, o, a);
}

jboolean android_net_NetworkInfo_isConnected(JNIEnv *e, jobject o, va_list a)
{
  (void)e;
  (void)o;
  (void)a;
  return arm_exec_network_enabled() ? JNI_TRUE : JNI_FALSE;
}

jboolean android_net_NetworkInfo_isAvailable(JNIEnv *e, jobject o, va_list a)
{
  (void)e;
  (void)o;
  (void)a;
  return arm_exec_network_enabled() ? JNI_TRUE : JNI_FALSE;
}

/* android.net.ConnectivityManager.TYPE_WIFI == 1 */
jint android_net_NetworkInfo_getType(JNIEnv *e, jobject o, va_list a)
{
  (void)e;
  (void)o;
  (void)a;
  return 1;
}

/* ---- Activity.getSplashMode() → 0 (no splash) ---- */
jint android_app_Activity_getSplashMode(JNIEnv *e, jobject o, va_list a)
{
  (void)e;
  (void)o;
  (void)a;
  return 0;
}
jint java_lang_Object_getSplashMode(JNIEnv *e, jobject o, va_list a)
{
  (void)e;
  (void)o;
  (void)a;
  return 0;
}
jint java_lang_Class_getSplashMode(JNIEnv *e, jobject o, va_list a)
{
  (void)e;
  (void)o;
  (void)a;
  return 0;
}

/* ---- Activity.triggerResizeCall() → no-op ---- */
void android_app_Activity_triggerResizeCall(JNIEnv *e, jobject o, va_list a)
{
  (void)e;
  (void)o;
  (void)a;
}
void java_lang_Object_triggerResizeCall(JNIEnv *e, jobject o, va_list a)
{
  (void)e;
  (void)o;
  (void)a;
}
void java_lang_Class_triggerResizeCall(JNIEnv *e, jobject o, va_list a)
{
  (void)e;
  (void)o;
  (void)a;
}

/* ---- Activity UI stubs ---- */
#define DEF_VOID3(name) \
   void android_app_Activity_##name(JNIEnv *e, jobject o, va_list a) \
   { (void)e; (void)o; (void)a; } \
   void java_lang_Object_##name(JNIEnv *e, jobject o, va_list a) \
   { (void)e; (void)o; (void)a; } \
   void java_lang_Class_##name(JNIEnv *e, jobject o, va_list a) \
   { (void)e; (void)o; (void)a; }
DEF_VOID3(hideSoftInput)
DEF_VOID3(startActivityIndicator)
DEF_VOID3(stopActivityIndicator)
#undef DEF_VOID3

/* ---- android.view.Display ---- */
jint android_view_Display_getDisplayId(JNIEnv *e, jobject o, va_list a)
{
  (void)e;
  (void)o;
  (void)a;
  return 0;
}
jint java_lang_Object_getDisplayId(JNIEnv *e, jobject o, va_list a)
{
  (void)e;
  (void)o;
  (void)a;
  return 0;
}
jint java_lang_Class_getDisplayId(JNIEnv *e, jobject o, va_list a)
{
  (void)e;
  (void)o;
  (void)a;
  return 0;
}

jint android_view_Display_getWidth(JNIEnv *e, jobject o, va_list a)
{
  (void)e;
  (void)o;
  (void)a;
  return arm_exec_fb_width();
}

jint android_view_Display_getHeight(JNIEnv *e, jobject o, va_list a)
{
  (void)e;
  (void)o;
  (void)a;
  return arm_exec_fb_height();
}

jint android_view_Display_getRotation(JNIEnv *e, jobject o, va_list a)
{
  (void)e;
  (void)o;
  (void)a;
  /* The emulated device's natural orientation is portrait.  Rotation and
   * DisplayMetrics must describe the same current display: UE polls this
   * every frame and swaps its render dimensions when they disagree. */
  return arm_exec_fb_width() > arm_exec_fb_height()
         ? 1 /* ROTATION_90 */ : 0 /* ROTATION_0 */;
}
jint java_lang_Object_getRotation(JNIEnv *e, jobject o, va_list a)
{
  return android_view_Display_getRotation(e, o, a);
}
jint java_lang_Class_getRotation(JNIEnv *e, jobject o, va_list a)
{
  return android_view_Display_getRotation(e, o, a);
}

/* Display refresh timing.  Frame pacers (Google's Swappy, which UE links as
 * libswappy.so) derive the vsync period as 1e9 / getRefreshRate(); with the
 * method unimplemented the rate came back 0, the period became infinite and the
 * pacer never decided a frame was due — the RHI thread parked inside
 * SwappyGL_swap forever.  Report the 60 Hz the emulator actually presents at,
 * with the offsets a typical device reports. */
#define LUNA_REFRESH_HZ 60.0f
#define LUNA_REFRESH_NS 16666667LL

jfloat android_view_Display_getRefreshRate(JNIEnv *e, jobject o, va_list a)
{
  (void)e;
  (void)o;
  (void)a;
  return LUNA_REFRESH_HZ;
}
jfloat java_lang_Object_getRefreshRate(JNIEnv *e, jobject o, va_list a)
{
  (void)e;
  (void)o;
  (void)a;
  return LUNA_REFRESH_HZ;
}
jfloat java_lang_Class_getRefreshRate(JNIEnv *e, jobject o, va_list a)
{
  (void)e;
  (void)o;
  (void)a;
  return LUNA_REFRESH_HZ;
}

/* Time from vsync to when the app's buffer is sampled; 0 is a valid answer and
 * is what devices without a measured offset report. */
jlong android_view_Display_getAppVsyncOffsetNanos(JNIEnv *e, jobject o, va_list a)
{
  (void)e;
  (void)o;
  (void)a;
  return 0;
}
jlong java_lang_Object_getAppVsyncOffsetNanos(JNIEnv *e, jobject o, va_list a)
{
  (void)e;
  (void)o;
  (void)a;
  return 0;
}
jlong java_lang_Class_getAppVsyncOffsetNanos(JNIEnv *e, jobject o, va_list a)
{
  (void)e;
  (void)o;
  (void)a;
  return 0;
}

/* Latest a buffer may be queued and still make the next vsync: one frame minus
 * the compositor's slack. */
jlong android_view_Display_getPresentationDeadlineNanos(JNIEnv *e, jobject o, va_list a)
{
  (void)e;
  (void)o;
  (void)a;
  return LUNA_REFRESH_NS + 1000000LL;
}
jlong java_lang_Object_getPresentationDeadlineNanos(JNIEnv *e, jobject o, va_list a)
{
  (void)e;
  (void)o;
  (void)a;
  return LUNA_REFRESH_NS + 1000000LL;
}
jlong java_lang_Class_getPresentationDeadlineNanos(JNIEnv *e, jobject o, va_list a)
{
  (void)e;
  (void)o;
  (void)a;
  return LUNA_REFRESH_NS + 1000000LL;
}

/* Display.getRealMetrics(DisplayMetrics outMetrics) — populate w/h/density.
 * Unity reads widthPixels/heightPixels/xdpi/ydpi/density from the outMetrics
 * object to set up its screen metrics.  CallVoidMethod from the ARM bridge
 * often passes a NULL args pointer, so arm_exec also calls this helper with
 * the outMetrics jobject read from guest registers. */
void
android_view_Display_fillMetrics(JNIEnv *e, jobject out)
{
  if (!e || !out) return;
  jclass cls = (*e)->FindClass(e, "android/util/DisplayMetrics");
  if (!cls) return;
  int w = arm_exec_fb_width(), h = arm_exec_fb_height();
  /* The density the screen is presented with, the one AConfiguration and the
   * bytecode VM's DisplayMetrics report too: dp = density x px. */
  float dpi = (float)lunaria_screen()->density;
  float density = dpi / 160.0f;
  jfieldID fw = (*e)->GetFieldID(e, cls, "widthPixels",   "I");
  jfieldID fh = (*e)->GetFieldID(e, cls, "heightPixels",  "I");
  jfieldID fd = (*e)->GetFieldID(e, cls, "density",       "F");
  jfieldID fs = (*e)->GetFieldID(e, cls, "scaledDensity", "F");
  jfieldID fx = (*e)->GetFieldID(e, cls, "xdpi",          "F");
  jfieldID fy = (*e)->GetFieldID(e, cls, "ydpi",          "F");
  jfieldID fi = (*e)->GetFieldID(e, cls, "densityDpi",    "I");
  if (fw) (*e)->SetIntField(e, out, fw, w);
  if (fh) (*e)->SetIntField(e, out, fh, h);
  if (fd) (*e)->SetFloatField(e, out, fd, density);
  if (fs) (*e)->SetFloatField(e, out, fs, density);
  if (fx) (*e)->SetFloatField(e, out, fx, dpi);
  if (fy) (*e)->SetFloatField(e, out, fy, dpi);
  if (fi) (*e)->SetIntField(e, out, fi, (jint)(dpi + 0.5f));
  fprintf(stderr, "[arm_jni] DisplayMetrics filled %dx%d density=%.1f\n",
          w, h, density);
}

void
android_view_Display_getRealMetrics(JNIEnv *e, jobject o, va_list a)
{
  (void)o;
  if (!JVM_VA_HAS_ARGS(a)) return;
  android_view_Display_fillMetrics(e, va_arg(a, jobject));
}
void
android_view_Display_getMetrics(JNIEnv *e, jobject o, va_list a)
{
  android_view_Display_getRealMetrics(e, o, a);
}
void java_lang_Object_getRealMetrics(JNIEnv *e, jobject o, va_list a)
{
  android_view_Display_getRealMetrics(e, o, a);
}
void java_lang_Class_getRealMetrics(JNIEnv *e, jobject o, va_list a)
{
  android_view_Display_getRealMetrics(e, o, a);
}
void java_lang_Object_getMetrics(JNIEnv *e, jobject o, va_list a)
{
  android_view_Display_getMetrics(e, o, a);
}
void java_lang_Class_getMetrics(JNIEnv *e, jobject o, va_list a)
{
  android_view_Display_getMetrics(e, o, a);
}

/* Display.getRealSize(Point out) / getSize(Point out).  The Point form is the
 * one most engines use to size their swapchain; it was missing while
 * getRealMetrics was present, so a caller that asked for the size this way got
 * an untouched 0x0 Point.  Same numbers as fillMetrics — one screen. */
static void
android_view_Display_fillPoint(JNIEnv *e, jobject out)
{
  if (!e || !out) return;
  jclass cls = (*e)->FindClass(e, "android/graphics/Point");
  if (!cls) return;
  jfieldID fx = (*e)->GetFieldID(e, cls, "x", "I");
  jfieldID fy = (*e)->GetFieldID(e, cls, "y", "I");
  if (fx) (*e)->SetIntField(e, out, fx, arm_exec_fb_width());
  if (fy) (*e)->SetIntField(e, out, fy, arm_exec_fb_height());
}

void
android_view_Display_getRealSize(JNIEnv *e, jobject o, va_list a)
{
  (void)o;
  if (!JVM_VA_HAS_ARGS(a)) return;
  android_view_Display_fillPoint(e, va_arg(a, jobject));
}
void android_view_Display_getSize(JNIEnv *e, jobject o, va_list a)
{
  android_view_Display_getRealSize(e, o, a);
}
void java_lang_Object_getRealSize(JNIEnv *e, jobject o, va_list a)
{
  android_view_Display_getRealSize(e, o, a);
}
void java_lang_Class_getRealSize(JNIEnv *e, jobject o, va_list a)
{
  android_view_Display_getRealSize(e, o, a);
}
void java_lang_Object_getSize(JNIEnv *e, jobject o, va_list a)
{
  android_view_Display_getRealSize(e, o, a);
}
void java_lang_Class_getSize(JNIEnv *e, jobject o, va_list a)
{
  android_view_Display_getRealSize(e, o, a);
}

/* PowerManager thermal API (API 29+).  The emulator never throttles, so the
 * status is permanently THERMAL_STATUS_NONE and a registered listener is never
 * called back — but the calls themselves have to exist, because a game that
 * cannot register its listener dies in its device-capability setup. */
jint android_os_PowerManager_getCurrentThermalStatus(JNIEnv *e, jobject o, va_list a)
{
  (void)e;
  (void)o;
  (void)a;
  return 0; /* THERMAL_STATUS_NONE */
}
void android_os_PowerManager_addThermalStatusListener(JNIEnv *e, jobject o, va_list a)
{
  (void)e;
  (void)o;
  (void)a;
}
void android_os_PowerManager_removeThermalStatusListener(JNIEnv *e, jobject o, va_list a)
{
  (void)e;
  (void)o;
  (void)a;
}
jfloat android_os_PowerManager_getThermalHeadroom(JNIEnv *e, jobject o, va_list a)
{
  (void)e;
  (void)o;
  (void)a;
  return 0.0f;
}

/* Debug.isDebuggerConnected(): nothing is attached to the guest. */
jint android_os_Debug_isDebuggerConnected(JNIEnv *e, jobject o, va_list a)
{
  (void)e;
  (void)o;
  (void)a;
  return JNI_FALSE;
}
jint android_os_Debug_waitingForDebugger(JNIEnv *e, jobject o, va_list a)
{
  (void)e;
  (void)o;
  (void)a;
  return JNI_FALSE;
}

/* Dex: (Class,String,String,Z)->Method / Field.  Must take va_list like every
 * other Call* stub — CallStaticObjectMethodA builds a fake va_list over the
 * jvalue array; a jvalue*-taking body read that struct as a pointer and
 * returned null, so Unity's AndroidAgent never got getInstance. */
jobject
com_unity3d_player_ReflectionHelper_getMethodID(JNIEnv *env, jobject object,
    va_list args)
{
  assert(env && object);
  jclass clazz = va_arg(args, jclass);
  jstring name = va_arg(args, jstring);
  jstring sig = va_arg(args, jstring);
  jboolean is_static = (jboolean)va_arg(args, int);
  if (!clazz || !name || !sig) return NULL;
  const char *utf1 = (*env)->GetStringUTFChars(env, name, NULL);
  const char *utf2 = (*env)->GetStringUTFChars(env, sig, NULL);
  if (!utf1 || !utf2) {
    if (utf1) (*env)->ReleaseStringUTFChars(env, name, utf1);
    if (utf2) (*env)->ReleaseStringUTFChars(env, sig, utf2);
    return NULL;
  }
  /* Unity immediately FromReflectedMethod()'s the result.  In this JVM a
   * jmethodID is already a Method-shaped object, so returning it matches
   * FromReflectedMethod's identity conversion. */
  jobject mid = is_static
                ? (jobject)(*env)->GetStaticMethodID(env, clazz, utf1, utf2)
                : (jobject)(*env)->GetMethodID(env, clazz, utf1, utf2);
  (*env)->ReleaseStringUTFChars(env, name, utf1);
  (*env)->ReleaseStringUTFChars(env, sig, utf2);
  return mid;
}

jobject
com_unity3d_player_ReflectionHelper_getFieldID(JNIEnv *env, jobject object,
    va_list args)
{
  assert(env && object);
  jclass clazz = va_arg(args, jclass);
  jstring name = va_arg(args, jstring);
  jstring sig = va_arg(args, jstring);
  jboolean is_static = (jboolean)va_arg(args, int);
  if (!clazz || !name || !sig) return NULL;
  const char *utf1 = (*env)->GetStringUTFChars(env, name, NULL);
  const char *utf2 = (*env)->GetStringUTFChars(env, sig, NULL);
  if (!utf1 || !utf2) {
    if (utf1) (*env)->ReleaseStringUTFChars(env, name, utf1);
    if (utf2) (*env)->ReleaseStringUTFChars(env, sig, utf2);
    return NULL;
  }
  jobject fid = is_static
                ? (jobject)(*env)->GetStaticFieldID(env, clazz, utf1, utf2)
                : (jobject)(*env)->GetFieldID(env, clazz, utf1, utf2);
  (*env)->ReleaseStringUTFChars(env, name, utf1);
  (*env)->ReleaseStringUTFChars(env, sig, utf2);
  return fid;
}

/* Unity queues callbacks from native threads to run on the Java main thread.
 * In headless emulation the ARM game loop IS the main thread, so jobs have
 * already run by the time this is called — just return without blocking. */
void
com_unity3d_player_UnityPlayer_executeMainThreadJobs(JNIEnv *env, jobject object, va_list args)
{
  (void)env;
  (void)object;
  (void)args;
}

/* Same method on the 2020+ service class */
void
com_unity3d_player_UnityPlayerForActivityOrService_executeMainThreadJobs(JNIEnv *env, jobject object, va_list args)
{
  (void)env;
  (void)object;
  (void)args;
}

void
com_unity3d_player_UnityPlayer_executeGLThreadJobs(JNIEnv *env, jobject object, va_list args)
{
  (void)env;
  (void)object;
  (void)args;
  arm_exec_drain_gl_thread_jobs();
}

/* UnityPlayer.currentActivity is the Activity instance launched by the process,
 * not an arbitrary instance of android.app.Activity.  Identity matters to
 * window state, lifecycle state, and fields installed by the application's
 * constructor. */
jobject
com_unity3d_player_UnityPlayer_currentActivity(JNIEnv *env, jobject object)
{
  (void)object;
  return (*env)->NewLocalRef(env, g_current_activity);
}

/* PlayAssetDeliveryUnityWrapper.init(UnityPlayer, Context) — static factory that
 * wraps Google Play Asset Delivery.  In emulation we have no Play Core, so return
 * a stub object; the engine will detect playCoreApiMissing()=true and fall back to
 * loading assets directly from the APK zip. */
jobject
com_unity3d_player_PlayAssetDeliveryUnityWrapper_init(JNIEnv *env, jclass clazz, va_list args)
{
  (void)args;
  static jobject sv;
  return jvm_cached_object(env, &sv, "com/unity3d/player/PlayAssetDeliveryUnityWrapper");
}

/* playCoreApiMissing() — return true so Unity skips Play Core and reads assets
 * straight from the APK (our asset_bridge already handles that path). */
jboolean
com_unity3d_player_PlayAssetDeliveryUnityWrapper_playCoreApiMissing(JNIEnv *env, jobject object)
{
  (void)env;
  (void)object;
  return 1;
}

/* Unity IAP: GooglePlayPurchasing.instance(IUnityCallback) — no Play Billing in
 * the emulator, but returning null makes AndroidJavaObject throw and a later
 * jproxy Runnable.run blows up mid-nativeRender.  Hand back a singleton stub.
 * Called via CallStaticObjectMethodA (jvalue*); values may be NULL. */
jobject
com_unity_purchasing_googleplay_GooglePlayPurchasing_instance(JNIEnv *env, jclass clazz, jvalue *values)
{
  (void)clazz;
  (void)values;
  static jobject sv;
  return jvm_cached_object(env, &sv, "com/unity/purchasing/googleplay/GooglePlayPurchasing");
}

jstring
com_blizzard_wtcg_hearthstone_DeviceSettings_GetModelNumber(JNIEnv *env, jobject object)
{
  return (*env)->NewStringUTF(env, "0");
}

/* Indexed and non-indexed MotionEvent getters have distinct JNI signatures. */
jfloat android_view_MotionEvent_getX__I(JNIEnv *e, jobject o, va_list a)
{
  return luna_event_x(motion_payload(e, o), va_arg(a, int));
}
jfloat android_view_MotionEvent_getY__I(JNIEnv *e, jobject o, va_list a)
{
  return luna_event_y(motion_payload(e, o), va_arg(a, int));
}
jfloat android_view_MotionEvent_getRawX__I(JNIEnv *e, jobject o, va_list a)
{
  return luna_event_x(motion_payload(e, o), va_arg(a, int));
}
jfloat android_view_MotionEvent_getRawY__I(JNIEnv *e, jobject o, va_list a)
{
  return luna_event_y(motion_payload(e, o), va_arg(a, int));
}
jint android_view_MotionEvent_findPointerIndex(JNIEnv *e, jobject o, va_list a)
{
  const lunaria_touch_event *ev = motion_payload(e, o);
  int id = va_arg(a, int);
  for (int i = 0; i < luna_event_count(ev); ++i)
    if (luna_event_id(ev, i) == id) return i;
  return -1;
}

/* Both getAxisValue overloads consume the same immutable MotionEvent payload
 * as getX/getY, including multiple pointer indices and POINTER_UP. */
static jfloat motion_axis_value(JNIEnv *env,jobject object,int axis,int index)
{
  const lunaria_touch_event *event=motion_payload(env,object);
  if (index<0 || index>=luna_event_count(event)) {
    jclass exception=(*env)->FindClass(env,"java/lang/IllegalArgumentException");
    (*env)->ThrowNew(env,exception,"pointerIndex");
    return 0;
  }
  return luna_event_axis(event,axis,index);
}
jfloat android_view_MotionEvent_getAxisValue__I(JNIEnv *env,jobject object,va_list args)
{
  return motion_axis_value(env,object,va_arg(args,int),0);
}
jfloat android_view_MotionEvent_getAxisValue__II(JNIEnv *env,jobject object,va_list args)
{
  int axis=va_arg(args,int),index=va_arg(args,int);
  return motion_axis_value(env,object,axis,index);
}
jfloat android_view_MotionEvent_getPressure__I(JNIEnv *env,jobject object,va_list args)
{
  return motion_axis_value(env,object,2,va_arg(args,int));
}

/* Basic obtain overload: its first argument is a time, not a source object. */
jobject android_view_MotionEvent_obtain__JJIFFI(JNIEnv *env,jclass cls,va_list args)
{
  (void)cls;
  lunaria_touch_event event={0};
  event.down_ms=va_arg(args,jlong);
  event.event_ms=va_arg(args,jlong);
  event.action=va_arg(args,int);
  event.x=(float)va_arg(args,double);
  event.y=(float)va_arg(args,double);
  int meta=va_arg(args,int);
  event.pointer_count=1;
  event.pointers[0]=(luna_touch_point){.id=0,.x=event.x,.y=event.y};
  jobject result=jvm_new_motion_event(jnienv_get_jvm(env),&event);
  if (result) {
    jclass type=(*env)->GetObjectClass(env,result);
    jfieldID field=(*env)->GetFieldID(env,type,"metaState","I");
    if (field) (*env)->SetIntField(env,result,field,meta);
    (*env)->DeleteLocalRef(env,type);
  }
  return result;
}

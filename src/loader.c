/*
 * Copyright © 2026 Yuichiro Nakada / Project Lunaria
 *
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/.
 */

#include <stdio.h>
#include <stdint.h>
#include <stdatomic.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include <unistd.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <libgen.h>
#ifndef _WIN32
#include <dlfcn.h>
#ifdef __linux__
#include <sys/mman.h>
#include <sys/sendfile.h>
#endif
#endif
#include <elf.h>
#ifndef _WIN32
#include <err.h>
#else
#include <stdarg.h>
#endif
#include <limits.h>
#include <signal.h>
#include <sys/stat.h>
#include <time.h>
#include "lunaria_os.h"
#ifdef _WIN32
#include "lunaria_vpn.h"
#include <pthread.h>
#endif
/* The bionic-compatible dlfcn entry points (src/linker/dlfcn.c). */
void dl_parse_library_path(const char *path, char *delim);
void *bionic_dlopen(const char *filename, int flag);
const char *bionic_dlerror(void);
void *bionic_dlsym(void *handle, const char *symbol);
int bionic_dlclose(void *handle);
#include "linker/linker.h"
#include "jvm/jvm.h"
#include "arm_exec.h"
#include "luna_boot.h"
#include "luna_google.h"
#include "dvm/dvm.h"

#ifdef _WIN32
/* This call targets the Android ELF loader, using Android flag values. */
#define RTLD_LOCAL 0
#define RTLD_NOW 2
static void warnx(const char *format, ...) {
  va_list args;
  va_start(args, format);
  vfprintf(stderr, format, args);
  va_end(args);
  fputc('\n', stderr);
}
static void errx(int status, const char *format, ...) {
  va_list args;
  va_start(args, format);
  vfprintf(stderr, format, args);
  va_end(args);
  fputc('\n', stderr);
  exit(status);
}
static void err(int status, const char *format, ...) {
  int saved = errno;
  va_list args;
  va_start(args, format);
  vfprintf(stderr, format, args);
  va_end(args);
  fprintf(stderr, ": %s\n", strerror(saved));
  exit(status);
}
#endif

/* Android library leaves are bounded independently of the host filesystem. */
#define LUNA_GUEST_NAME_MAX 255

static lunaria_touch_event
touch_to_lunaria(const ArmExecTouchEvent *te)
{
  return *te;
}
#include "dvm/dvm_media.h"

/* Exposed from arm_exec.cpp for diagnostic dumps */
extern void arm_exec_svc_ring_dump(void);
extern void arm64_exec_svc_ring_dump(void);

/* Load APK-private AArch64 DT_NEEDED libraries before their consumer.  The
 * old A64 path named a handful of Unity/UE libraries explicitly, so a normal
 * dependency such as libunity.so -> libmain.so was silently left unresolved.
 * Android system libraries are provided by Lunaria's SVC/runtime bridge and
 * therefore deliberately have no guest ELF beside the APK libraries. */
static int elf_dep_seen(const char *name, char seen[][LUNA_GUEST_NAME_MAX + 1], size_t n)
{
  for (size_t i = 0; i < n; ++i)
    if (!strcmp(name, seen[i])) return 1;
  return 0;
}

static int elf_vaddr_to_offset(const Elf64_Phdr *ph, size_t n,
                               Elf64_Addr va, Elf64_Off *off)
{
  for (size_t i = 0; i < n; ++i) {
    if (ph[i].p_type != PT_LOAD) continue;
    if (va >= ph[i].p_vaddr && va < ph[i].p_vaddr + ph[i].p_filesz) {
      *off = ph[i].p_offset + (va - ph[i].p_vaddr);
      return 1;
    }
  }
  return 0;
}

static size_t elf_read_needed(const char *path,
                              char names[][LUNA_GUEST_NAME_MAX + 1], size_t cap)
{
  FILE *f = fopen(path, "rb");
  Elf64_Ehdr eh = {0};
  Elf64_Phdr *ph = NULL;
  size_t count = 0;
  unsigned char ident[EI_NIDENT];
  if (!f || fread(ident, sizeof ident, 1, f) != 1 ||
      memcmp(ident, ELFMAG, SELFMAG) || ident[EI_DATA] != ELFDATA2LSB)
    goto out;
  const bool elf32 = ident[EI_CLASS] == ELFCLASS32;
  if (ident[EI_CLASS] != ELFCLASS32 && ident[EI_CLASS] != ELFCLASS64) goto out;
  rewind(f);
  if (elf32) {
    Elf32_Ehdr h;
    if (fread(&h, sizeof h, 1, f) != 1 || h.e_machine != EM_ARM ||
        h.e_phentsize != sizeof(Elf32_Phdr)) goto out;
    eh.e_phnum = h.e_phnum;
    eh.e_phoff = h.e_phoff;
  } else {
    if (fread(&eh, sizeof eh, 1, f) != 1 || eh.e_machine != EM_AARCH64 ||
        eh.e_phentsize != sizeof(Elf64_Phdr)) goto out;
  }
  if (!eh.e_phnum) goto out;
  ph = calloc(eh.e_phnum, sizeof *ph);
  if (!ph || fseeko(f, (off_t)eh.e_phoff, SEEK_SET)) goto out;
  for (size_t i = 0; i < eh.e_phnum; ++i) {
    if (elf32) {
      Elf32_Phdr h;
      if (fread(&h, sizeof h, 1, f) != 1) goto out;
      ph[i] = (Elf64_Phdr) {
        .p_type=h.p_type, .p_flags=h.p_flags,
                          .p_offset=h.p_offset, .p_vaddr=h.p_vaddr, .p_paddr=h.p_paddr,
                                                                    .p_filesz=h.p_filesz, .p_memsz=h.p_memsz, .p_align=h.p_align
      };
    } else if (fread(&ph[i], sizeof ph[i], 1, f) != 1) goto out;
  }

  const Elf64_Phdr *dynamic = NULL;
  for (size_t i = 0; i < eh.e_phnum; ++i)
    if (ph[i].p_type == PT_DYNAMIC) {
      dynamic = &ph[i];
      break;
    }
  if (!dynamic || !dynamic->p_filesz) goto out;

  const size_t dyn_size = elf32 ? sizeof(Elf32_Dyn) : sizeof(Elf64_Dyn);
  size_t ndyn = dynamic->p_filesz / dyn_size;
  Elf64_Dyn *dyn = calloc(ndyn, sizeof *dyn);
  if (!dyn || fseeko(f, (off_t)dynamic->p_offset, SEEK_SET)) {
    free(dyn);
    goto out;
  }
  for (size_t i = 0; i < ndyn; ++i) {
    if (elf32) {
      Elf32_Dyn d;
      if (fread(&d, sizeof d, 1, f) != 1) {
        free(dyn);
        goto out;
      }
      dyn[i].d_tag = d.d_tag;
      dyn[i].d_un.d_val = d.d_un.d_val;
    } else if (fread(&dyn[i], sizeof dyn[i], 1, f) != 1) {
      free(dyn);
      goto out;
    }
  }
  Elf64_Addr strtab_va = 0;
  for (size_t i = 0; i < ndyn && dyn[i].d_tag != DT_NULL; ++i)
    if (dyn[i].d_tag == DT_STRTAB) strtab_va = dyn[i].d_un.d_ptr;
  Elf64_Off strtab_off;
  if (!strtab_va || !elf_vaddr_to_offset(ph, eh.e_phnum,
                                         strtab_va, &strtab_off)) {
    free(dyn);
    goto out;
  }
  for (size_t i = 0; i < ndyn && dyn[i].d_tag != DT_NULL && count < cap; ++i) {
    if (dyn[i].d_tag != DT_NEEDED) continue;
    if (fseeko(f, (off_t)(strtab_off + dyn[i].d_un.d_val), SEEK_SET)) continue;
    size_t len = 0;
    int ch;
    while (len < LUNA_GUEST_NAME_MAX && (ch = fgetc(f)) != EOF && ch != '\0')
      names[count][len++] = (char)ch;
    names[count][len] = '\0';
    if (len && (ch == '\0' || len == LUNA_GUEST_NAME_MAX)) ++count;
  }
  free(dyn);
out:
  free(ph);
  if (f) fclose(f);
  return count;
}

/* A directory of real AArch64 Android platform libraries.
 *
 * Everything the emulator answers with an SVC thunk costs the guest a JIT
 * exit, and the measurements put libm alone — pow and sincosf — at 40% of
 * every exit Cross Worlds makes.  Those are pure computation with no business
 * leaving the JIT at all; the right fix is the same code a device runs, as
 * guest code.  Point LUNARIA_SYSLIB_DIR at a directory holding them (an
 * Android NDK ships an arm64 libm.so under
 * build-tools/<v>/renderscript/lib/intermediates/arm64-v8a/), and any
 * DT_NEEDED that is not beside the APK's own libraries is looked up there
 * before being left to the SVC bridge.  Unset, nothing changes. */
static const char *a64_syslib_dir(void)
{
  static const char *dir;
  static int probed;
  if (!probed) {
    probed = 1;
    dir = getenv("LUNARIA_SYSLIB_DIR");
    if (dir && !*dir) dir = NULL;
  }
  return dir;
}

/* Resolve the same platform images that APK installation exposes. */
static bool a64_platform_image_path(char *path, size_t size, const char *sys,
                                     const char *name)
{
  const bool bionic = luna_streq(name, "libc.so") || luna_streq(name, "libm.so") ||
                      luna_streq(name, "libdl.so");
  if (!bionic || lunaria_sdk_int() >= 29) {
    const char *dir = bionic ? "apex/com.android.runtime/lib64/bionic" : "system/lib64";
    int n = snprintf(path, size, "%s/android/%s/%s", sys, dir, name);
    if (n >= 0 && (size_t)n < size && arm64_elf_is_arm64(path)) return true;
  }
  if (luna_streq(name, "libc.so")) {
    int n = snprintf(path, size, "%s/libc-pure.so", sys);
    if (n >= 0 && (size_t)n < size && arm64_elf_is_arm64(path)) return true;
  }
  int n = snprintf(path, size, "%s/%s", sys, name);
  return n >= 0 && (size_t)n < size && arm64_elf_is_arm64(path);
}

/* Platform libraries every Android process sees before any app DSO loads.
 *
 * The ELF-on-the-command-line path used to do this; the APK-process path
 * (`--apk-process-arm64`) did not, so the first System.loadLibrary that
 * imported a bionic data symbol (optarg, for Crashlytics) failed with
 * "cannot locate symbol" even though syslib-arm64 held the real image.
 * A device does not have two linkers — preload once, for every entry. */
static void a64_preload_platform_libs(void)
{
  if (arm64_exec_map_interpreter() < 0)
    warnx("failed to map the Android ELF interpreter");
  const char *sys = a64_syslib_dir();
  char libpath[PATH_MAX];
  struct stat stbuf;

  /* The emulator's own libc (guest malloc, string and time functions) needs no
   * platform images, only the file the build leaves in syslib-arm64.  With
   * LUNARIA_SYSLIB_DIR unset that directory beside the binary is used, so an
   * ELF started straight from the command line binds the same library as an
   * app does and names only it provides (strlcat, ...) resolve. */
  const char *guest_dir = sys;
  if (!guest_dir && stat("syslib-arm64", &stbuf) == 0 && S_ISDIR(stbuf.st_mode))
    guest_dir = "syslib-arm64";

  /* Publish guest ABI entry points before libc pulls in libdl, whose
   * relocations need the linker entry points at load time. */
  if (guest_dir) {
    const char *off = getenv("LUNARIA_GUEST_LIBC");
    if (!(off && luna_streq(off, "0")) &&
        (size_t)snprintf(libpath, sizeof libpath,
                         "%s/liblunaria_guest.so", guest_dir) < sizeof libpath &&
        stat(libpath, &stbuf) == 0 && arm64_elf_is_arm64(libpath)) {
      printf("preloading arm64 guest libc: %s\n", libpath);
      if (arm64_exec_load_library(libpath, 0) < 0)
        warnx("failed to load guest libc %s", libpath);
    }
  }

  if (!sys) return;

  /* libc as a pure-code provider only — see the comment at the ELF-path
   * call site.  Full ctor/TLS bootstrap is still the emulator's job. */
  {
    if (a64_platform_image_path(libpath, sizeof libpath, sys, "libc.so")) {
      printf("preloading arm64 pure-code library: %s\n", libpath);
      if (arm64_exec_load_library(libpath, 0) < 0)
        warnx("failed to load pure-code library %s", libpath);
    }
  }

  /* The platform libraries a process reads out of /proc/self/maps and the ELF files on disk
   * (the dynamic linker's front end libdl, liblog, libstdc++): present, with their real
   * code, when the platform's own images were installed beside the runtime. */
  {
    static const char *const platform[] = {"libdl.so", "liblog.so", "libstdc++.so", NULL};
    for (const char *const *lib = platform; *lib; ++lib) {
      if (a64_platform_image_path(libpath, sizeof libpath, sys, *lib)) {
        printf("preloading arm64 platform image: %s\n", libpath);
        if (arm64_exec_load_library(libpath, 0) < 0)
          warnx("failed to load platform image %s", libpath);
      }
    }
  }

  /* The ART runtime images every zygote child has mapped (see lib/stub.c). */
  {
    static const char *const art_images[] = {
      "libart.so", "libartbase.so", "libdexfile.so", "libnativeloader.so", NULL
    };
    for (const char *const *img = art_images; *img; ++img) {
      /* The platform's own image, when one was extracted (scripts/extract-android-apex.sh):
       * mapped as the zygote has it, not run. */
      if ((size_t)snprintf(libpath, sizeof libpath, "%s/android/apex/com.android.art/lib64/%s", sys, *img) <
            sizeof libpath &&
          stat(libpath, &stbuf) == 0 && arm64_elf_is_arm64(libpath)) {
        printf("mapping arm64 runtime image: %s\n", libpath);
        if (arm64_exec_map_image(libpath) < 0)
          warnx("failed to map runtime image %s", libpath);
        continue;
      }
      if ((size_t)snprintf(libpath, sizeof libpath, "%s/%s", sys, *img) < sizeof libpath &&
          stat(libpath, &stbuf) == 0 && arm64_elf_is_arm64(libpath)) {
        printf("preloading arm64 ART image: %s\n", libpath);
        if (arm64_exec_load_library(libpath, 0) < 0)
          warnx("failed to load ART image %s", libpath);
      }
    }
  }
}

static bool elf_matches(const char *path, bool elf64)
{
  unsigned char ident[EI_NIDENT];
  uint16_t type, machine;
  FILE *f = fopen(path, "rb");
  if (!f) return false;
  bool ok = fread(ident, sizeof ident, 1, f) == 1 &&
            fread(&type, sizeof type, 1, f) == 1 && fread(&machine, sizeof machine, 1, f) == 1 &&
            !memcmp(ident, ELFMAG, SELFMAG) && ident[EI_DATA] == ELFDATA2LSB &&
            ident[EI_CLASS] == (elf64 ? ELFCLASS64 : ELFCLASS32) &&
            machine == (elf64 ? EM_AARCH64 : EM_ARM);
  fclose(f);
  return ok;
}

static bool elf_preload_needed(const char *path, const char *dir,
                               char seen[][LUNA_GUEST_NAME_MAX + 1], size_t *seen_n, bool elf64)
{
  char needed[64][LUNA_GUEST_NAME_MAX + 1];
  size_t n = elf_read_needed(path, needed, 64);
  for (size_t i = 0; i < n; ++i) {
    /* A64 libc is already in the process namespace. Its native ABI goes
     * through the runtime and its stateless exports use the preloaded image. */
    if (elf64 && luna_streq(needed[i], "libc.so")) continue;
    char dep_path[PATH_MAX];
    struct stat st;
    if (elf_dep_seen(needed[i], seen, *seen_n)) continue;
    if (*seen_n < 128) {
      memcpy(seen[*seen_n], needed[i], LUNA_GUEST_NAME_MAX + 1);
      seen[*seen_n][LUNA_GUEST_NAME_MAX] = '\0';
      ++*seen_n;
    }
    size_t dir_len = strlen(dir), name_len = strnlen(needed[i], LUNA_GUEST_NAME_MAX + 1);
    if (dir_len + name_len + 1 > sizeof dep_path) {
      warnx("AArch64 dependency path too long: %s", needed[i]);
      continue;
    }
    memcpy(dep_path, dir, dir_len);
    memcpy(dep_path + dir_len, needed[i], name_len + 1);
    if (stat(dep_path, &st) != 0 || !elf_matches(dep_path, elf64)) {
      /* Not beside the APK's libraries.  Before handing it to the SVC
       * bridge, look for the real thing among the platform libraries. */
      const char *sys = elf64 ? a64_syslib_dir() : NULL;
      if (sys) {
        char cand[PATH_MAX];
        if (a64_platform_image_path(cand, sizeof cand, sys, needed[i])) {
          if (arm_exec_link_library(cand) < 0)
            warnx("failed to load platform library %s", cand);
        }
      }
      continue;
    }
    if (!elf_preload_needed(dep_path, dir, seen, seen_n, elf64)) return false;
    if (arm_exec_link_library(dep_path) < 0) {
      warnx("failed to load ELF dependency %s", dep_path);
      return false;
    }
  }
  return true;
}

bool arm_loader_load_needed(const char *path, bool elf64)
{
  char dir[PATH_MAX];
  char seen[128][LUNA_GUEST_NAME_MAX + 1];
  size_t seen_n = 0;
  const char *slash = path ? strrchr(path, '/') : NULL;
  size_t n = slash ? (size_t)(slash - path) + 1u : 0u;
  if (!path || n >= sizeof dir) return false;
  memcpy(dir, path, n);
  dir[n] = '\0';
  /* Do not revisit the root through a dependency cycle. */
  const char *leaf = slash ? slash + 1 : path;
  snprintf(seen[seen_n++], sizeof seen[0], "%s", leaf);
  return elf_preload_needed(path, dir, seen, &seen_n, elf64);
}

void arm64_loader_load_needed(const char *path)
{
  (void)arm_loader_load_needed(path, true);
}

static void a64_preload_needed(const char *path, const char *dir,
                               char seen[][LUNA_GUEST_NAME_MAX + 1], size_t *seen_n)
{
  (void)elf_preload_needed(path, dir, seen, seen_n, true);
}

/* LUNARIA_TOUCH_FIFO — taps arriving while the emulator is already running.
 *
 * LUNARIA_TOUCH_TEST can only describe a script written before launch, keyed
 * on a pump frame number.  Anything that waits on the network — a title
 * screen that asks to be tapped once the session is up — lands on a different
 * frame every run, so a fixed script either fires too early or not at all.
 *
 * This is the same injection path, driven from outside instead: a FIFO whose
 * lines are "x,y" or "x,y,hold", the coordinates being percentages of the
 * framebuffer by default (see touch_parse_coord below).  Reads are
 * non-blocking and happen once per pump frame, so an empty FIFO costs one
 * read(2) that returns EAGAIN.  Held taps finish on a later frame, which is
 * what a guest expects — a DOWN and an UP in the same frame is not a tap.
 */
#define TF_MAX 16
static struct {
  float x, y;
  int up_frame;
} g_tf_hold[TF_MAX];
static int g_tf_nhold;
static intptr_t g_tf_fd = -2;
static char g_tf_buf[256];
static size_t g_tf_len;

/* One coordinate of a tap, for every LUNARIA_TOUCH_* spelling.
 *
 * A percentage of the framebuffer is the default reading of a bare number.
 * The window size is a launch option here (LUNARIA_WIDTH / LUNARIA_HEIGHT)
 * and a device property everywhere else, but a game's layout is the same
 * layout at every size: "50,92" presses the button at the bottom middle on
 * any screen, while the pixel pair that hit it at 1280x720 presses empty
 * background at 1920x1080.  Coordinates written down once and replayed
 * against a differently-sized run were exactly the trap the Cross Worlds
 * notes record ("the old 512,505 now lands on Sign in with X").
 *
 * "50%" says the same thing explicitly.  An exact guest pixel is still
 * reachable as "640px" -- needed when a coordinate came from a screenshot
 * or a guest-side dump rather than from looking at the layout.
 *
 * Returns 0 and leaves *out untouched when the text is not a coordinate.
 * *end, when given, receives the first character not consumed.
 */
static int touch_parse_coord(const char *s, int extent, float *out,
                             const char **end)
{
  char *stop = NULL;
  double v;
  if (!s) return 0;
  while (*s == ' ' || *s == '\t') ++s;
  v = strtod(s, &stop);
  if (stop == s) return 0;
  while (*stop == ' ' || *stop == '\t') ++stop;
  if (stop[0] == 'p' && stop[1] == 'x') {
    stop += 2;                      /* guest pixels, verbatim */
  } else {
    if (stop[0] == '%') ++stop;     /* "50%" and "50" mean the same thing */
    v = v * (double)extent / 100.0;
  }
  if (v < 0.0) return 0;
  if (extent > 0 && v > (double)(extent - 1)) v = (double)(extent - 1);
  *out = (float)v;
  if (end) *end = stop;
  return 1;
}

/* "x,y" in either spelling, as one pair. */
static int touch_parse_xy(const char *s, float *x, float *y, const char **end)
{
  const char *p = NULL;
  const int w = arm_exec_fb_width(), h = arm_exec_fb_height();
  if (!touch_parse_coord(s, w, x, &p)) return 0;
  while (*p == ' ' || *p == '\t') ++p;
  if (*p != ',') return 0;
  if (!touch_parse_coord(p + 1, h, y, &p)) return 0;
  if (end) *end = p;
  return 1;
}

static bool activity_forward_key(int key);
static void touch_fifo_line(const char *line, int frame_count)
{
  float x = -1, y = -1;
  int hold = 6;
  const char *rest = NULL;
  /* "key N": Android keycode N, down and up (4 is Back).  It goes where a
   * key from the keyboard would: the focused Android window, else the guest. */
  if (!strncmp(line, "key ", 4)) {
    const int code = atoi(line + 4);
    if (code > 0) {
      if(!activity_forward_key(code))arm_exec_android_key(code);
      fprintf(stderr, "[loader] TOUCH_FIFO key %d frame %d\n", code, frame_count);
    }
    return;
  }
  /* "shot [-ui] [path]": a screenshot of the window as it looks (emulator UI included), written to
   * path, or to the default place when none is given.  What F12 does, for a script.  -ui takes the
   * picture in the component process that has a window of its own (the Google sign-in screen is one,
   * apart from the game's): it finds the request in "<fifo>.ui-shot", whose text is the path. */
  if (!strncmp(line, "shot", 4) && (line[4] == '\0' || line[4] == ' ' || line[4] == '\n')) {
    char path[512] = "";
    const char *arg = line + 4;
    while (*arg == ' ') ++arg;
    const bool ui = !strncmp(arg, "-ui", 3) && (arg[3] == '\0' || arg[3] == ' ');
    if (ui) arg += 3;
    while (*arg == ' ') ++arg;
    snprintf(path, sizeof path, "%s", arg);
    path[strcspn(path, "\r\n")] = '\0';
    if (ui) {
      const char *trigger = getenv("LUNARIA_UI_SHOT_TRIGGER");
      FILE *f = trigger ? luna_file_fopen(trigger, "wb") : NULL;
      if (f) {
        fprintf(f, "%s", path);
        fclose(f);
      }
      fprintf(stderr, "[loader] TOUCH_FIFO shot -ui %s frame %d%s\n", path[0] ? path : "(default)", frame_count,
              f ? "" : " (no trigger file)");
      return;
    }
    arm_exec_request_screenshot(path[0] ? path : NULL);
    fprintf(stderr, "[loader] TOUCH_FIFO shot %s frame %d\n", path[0] ? path : "(default)", frame_count);
    return;
  }
  /* "tap -ui x,y": a tap, in the pixels of the component process that has a window of its own, at x,y.
   * The coordinates go to that process through "<fifo>.ui-tap" untouched: they are not the game's. */
  if (!strncmp(line, "tap -ui ", 8)) {
    const char *trigger = getenv("LUNARIA_UI_TAP_TRIGGER");
    FILE *f = trigger ? luna_file_fopen(trigger, "wb") : NULL;
    if (f) {
      fprintf(f, "%s", line + 8);
      fclose(f);
    }
    fprintf(stderr, "[loader] TOUCH_FIFO tap -ui %s frame %d%s", line + 8, frame_count, f ? "\n" : " (no trigger file)\n");
    return;
  }
  /* "text <chars>" types into the on-screen field the way the host keyboard does
   * (GLFW's char callback -> luna_ime_char); "enter" is the Return key.  Both
   * are ignored while no field has the keyboard, as a physical key would be. */
  if (!strncmp(line, "text ", 5)) {
    const unsigned char *u = (const unsigned char *)line + 5;
    while (*u && *u != '\n') {
      uint32_t cp = *u;
      int extra = cp >= 0xf0 ? 3 : cp >= 0xe0 ? 2 : cp >= 0xc0 ? 1 : 0;
      if (extra) cp &= 0x3f >> extra;
      ++u;
      for (; extra && (*u & 0xc0) == 0x80; --extra, ++u) cp = (cp << 6) | (*u & 0x3f);
      luna_ime_char(cp);
    }
    fprintf(stderr, "[loader] TOUCH_FIFO text frame %d\n", frame_count);
    return;
  }
  if (!strncmp(line, "enter", 5)) {
    luna_ime_key(257 /* GLFW_KEY_ENTER */, 0, 1, 0);
    luna_ime_key(257, 0, 0, 0);
    fprintf(stderr, "[loader] TOUCH_FIFO enter frame %d\n", frame_count);
    return;
  }
  /* Explicit samples use the same host input route as a physical drag. */
  static const char *const commands[] = { "down ", "up ", "move " };
  for (int action = 0; action < 3; ++action) {
    const size_t n = strlen(commands[action]);
    if (!strncmp(line, commands[action], n)) {
      if (!touch_parse_xy(line + n, &x, &y, &rest)) return;
      while (*rest == ' ' || *rest == '\t') ++rest;
      if (*rest) return;
      arm_exec_touch_push(action, x, y);
      fprintf(stderr, "[loader] TOUCH_FIFO sample action=%d (%.0f,%.0f) frame %d\n",
              action, x, y, frame_count);
      return;
    }
  }
  if (!touch_parse_xy(line, &x, &y, &rest)) return;
  while (*rest == ' ' || *rest == '\t') ++rest;
  if (*rest == ',') hold = atoi(rest + 1);
  if (hold < 1) hold = 1;
  arm_exec_touch_push(0, x, y);
  fprintf(stderr, "[loader] TOUCH_FIFO DOWN (%.0f,%.0f) frame %d hold=%d\n",
          x, y, frame_count, hold);
  if (g_tf_nhold < TF_MAX) {
    g_tf_hold[g_tf_nhold].x = x;
    g_tf_hold[g_tf_nhold].y = y;
    g_tf_hold[g_tf_nhold].up_frame = frame_count + hold;
    ++g_tf_nhold;
  } else {
    arm_exec_touch_push(1, x, y);
  }
}

static void touch_fifo_tick(int frame_count)
{
  /* Finish the taps whose hold has run out, and keep the rest pressed. */
  for (int i = 0; i < g_tf_nhold; ) {
    if (frame_count >= g_tf_hold[i].up_frame) {
      arm_exec_touch_push(1, g_tf_hold[i].x, g_tf_hold[i].y);
      fprintf(stderr, "[loader] TOUCH_FIFO UP (%.0f,%.0f) frame %d\n",
              g_tf_hold[i].x, g_tf_hold[i].y, frame_count);
      g_tf_hold[i] = g_tf_hold[--g_tf_nhold];
    } else {
      arm_exec_touch_push(2, g_tf_hold[i].x, g_tf_hold[i].y);
      ++i;
    }
  }

  if (g_tf_fd == -2) {
    const char *path = getenv("LUNARIA_TOUCH_FIFO");
    g_tf_fd = -1;
    if (path && *path) {
      g_tf_fd = luna_os_command_pipe_open(path);
      if (g_tf_fd < 0)
        fprintf(stderr, "[loader] TOUCH_FIFO open(%s): %s\n",
                path, strerror(errno));
      else
        fprintf(stderr, "[loader] TOUCH_FIFO listening on %s "
                        "(echo 'x,y[,hold]' > %s; x and y are percentages of "
                        "the %dx%d framebuffer unless written as '640px')\n",
                path, path, arm_exec_fb_width(), arm_exec_fb_height());
    }
  }
  if (g_tf_fd < 0) return;

  for (;;) {
    char chunk[128];
    ptrdiff_t n = luna_os_command_pipe_read(g_tf_fd, chunk, sizeof chunk);
    if (n <= 0) break;
    for (ptrdiff_t i = 0; i < n; ++i) {
      if (chunk[i] == '\n' || chunk[i] == ';') {
        g_tf_buf[g_tf_len] = '\0';
        if (g_tf_len) touch_fifo_line(g_tf_buf, frame_count);
        g_tf_len = 0;
      } else if (g_tf_len + 1 < sizeof g_tf_buf) {
        g_tf_buf[g_tf_len++] = chunk[i];
      }
    }
  }
}
#undef TF_MAX

/* LUNARIA_TOUCH_TEST replay, shared by the pump loops.
 *
 * x,y[;x,y...] taps, one after another: LUNARIA_TOUCH_FRAME is the first
 * tap's DOWN frame, LUNARIA_TOUCH_HOLD its length, LUNARIA_TOUCH_GAP the wait
 * before the next.  Injection goes through arm_exec_touch_push(), which routes
 * through the emulator's own window layer first, so these taps can press a
 * dialog the emulator is showing as well as reach the guest.
 *
 * More than one point because a dialog is more than one press: a terms gate
 * wants a checkbox and then Confirm, in that order. */
static void touch_test_tick(int frame_count)
{
  touch_fifo_tick(frame_count);
#define TT_MAX 8
  static float tt_x[TT_MAX], tt_y[TT_MAX], tt_x2[TT_MAX], tt_y2[TT_MAX];
  static int tt_n = -1, tt_frame = 60, tt_hold = 10, tt_gap = 60;
  if (tt_n < 0) {
    tt_n = 0;
    const char *tt = getenv("LUNARIA_TOUCH_TEST");
    for (const char *p = tt; p && *p && tt_n < TT_MAX; ) {
      float x = -1, y = -1, x2 = -1, y2 = -1;
      const char *after = NULL;
      if (touch_parse_xy(p, &x, &y, &after)) {
        /* "x,y>x2,y2" drags: the press travels to the second point over
         * the hold, one MOVE a frame, and lifts there. */
        if (*after == '>' && !touch_parse_xy(after + 1, &x2, &y2, NULL)) x2 = y2 = -1;
        if (x2 < 0) {
          x2 = x;
          y2 = y;
        }
        tt_x[tt_n] = x;
        tt_y[tt_n] = y;
        tt_x2[tt_n] = x2;
        tt_y2[tt_n] = y2;
        ++tt_n;
      }
      const char *semi = strchr(p, ';');
      if (!semi) break;
      p = semi + 1;
    }
    const char *tf = getenv("LUNARIA_TOUCH_FRAME");
    if (tf) {
      int v = atoi(tf);
      if (v > 0) tt_frame = v;
    }
    const char *th = getenv("LUNARIA_TOUCH_HOLD");
    if (th) {
      int v = atoi(th);
      if (v > 0) tt_hold = v;
    }
    const char *tg = getenv("LUNARIA_TOUCH_GAP");
    if (tg) {
      int v = atoi(tg);
      if (v > 0) tt_gap = v;
    }
  }
  if (tt_n <= 0) return;
  const int stride = tt_hold + tt_gap;
  /* The pump can step more than one frame between ticks; an edge is crossed,
   * not landed on. */
  static int prev_frame = -1;
  const int prev = prev_frame;
  prev_frame = frame_count;
  for (int t = 0; t < tt_n; ++t) {
    const int down = tt_frame + t * stride;
    if (prev < down && frame_count >= down) {
      arm_exec_touch_push(0, tt_x[t], tt_y[t]);  /* ACTION_DOWN */
      fprintf(stderr, "[loader] TOUCH_TEST[%d] DOWN (%.0f,%.0f) frame %d\n",
              t, tt_x[t], tt_y[t], frame_count);
    }
    /* ACTION_MOVE every frame while held: Unity keeps the touch active */
    if (frame_count > down && frame_count < down + tt_hold) {
      const float f = (float)(frame_count - down) / (float)tt_hold;
      arm_exec_touch_push(2, tt_x[t] + (tt_x2[t] - tt_x[t]) * f,
                          tt_y[t] + (tt_y2[t] - tt_y[t]) * f);
    }
    if (prev < down + tt_hold && frame_count >= down + tt_hold) {
      arm_exec_touch_push(1, tt_x2[t], tt_y2[t]);  /* ACTION_UP */
      fprintf(stderr, "[loader] TOUCH_TEST[%d] UP (%.0f,%.0f) frame %d (hold=%d)\n",
              t, tt_x2[t], tt_y2[t], frame_count, tt_hold);
    }
  }
#undef TT_MAX
}

/* The same replay for hosts that count presented frames themselves (iOS). */
void luna_touch_test_tick(int frame_count) { touch_test_tick(frame_count); }

/* Set by the AArch64 run paths so the stall dump reports the A64 JIT state
 * instead of the (idle) A32 one. */
static int g_dump_arm64;

static uint64_t frame_now_ns(void)
{
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

/* Scheduler watchdog, every 10 seconds: a guest thread or heap lock that was
 * lost shows up here by name. */
static void watchdog_tick(void)
{
  static int enabled = -1;
  if (enabled < 0) {
    const char *value = getenv("LUNARIA_SCHED_WATCHDOG");
    const char *pc = getenv("LUNARIA_PC_HISTO");
    enabled = (value && luna_streq(value, "1")) || (pc && *pc && *pc != '0');
  }
  if (!enabled) return;
  static double last;
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  const double now = (double)ts.tv_sec + (double)ts.tv_nsec * 1e-9;
  if (!(last > 0.0)) last = now;
  if (now - last < 10.0) return;
  last = now;
  arm_exec_watchdog_tick();
}

/* A guest that stops presenting is the shape every "it just sits there" bug
 * takes, and it is invisible from the outside: the pump loop keeps spinning
 * at full speed with nothing behind it.  Watch the guest's own present count
 * and, when it stops moving, dump the guest thread state from the pump loop
 * itself.  The same dump used to be reachable only through SIGUSR1, which
 * runs the (decidedly not async-signal-safe) dumper on whatever thread the
 * signal lands on and takes the process down with it.
 *
 * Set LUNARIA_STALL_S to the number of seconds without a present before
 * collecting a report. */
static void stall_watch_tick(void)
{
  static double next_s;
  static bool configured;
  static uint64_t last_swaps;
  static double last_change;
  static int reports;

  if (!configured) {
    const char *e = getenv("LUNARIA_STALL_S");
    next_s = e && *e ? atof(e) : 0.0;
    configured = true;
  }
  if (!(next_s > 0.0)) return;

  const double now = (double)frame_now_ns() * 1e-9;
  const uint64_t swaps = arm_exec_guest_swap_count();
  if (swaps != last_swaps) {
    last_swaps = swaps;
    last_change = now;
    reports = 0;
    return;
  }
  /* Nothing to say before the guest has presented at all: startup legitimately
   * takes tens of seconds, and the pump loop is the only thing running. */
  if (swaps == 0 || now - last_change < next_s) return;
  if (reports >= 8) return;

  fprintf(stderr, "[stall] guest has not presented for %.1fs "
                  "(%llu presents so far) — dumping guest threads #%d "
                  "(LUNARIA_STALL_S=0 to silence)\n",
          now - last_change, (unsigned long long)swaps, reports);
  ++reports;
  arm64_exec_svc_ring_dump();
  last_change = now;   /* re-arm, so a long stall reports periodically */
}

/* The other half of the same diagnostic: a guest that is presenting happily
 * while the game itself has stopped getting anywhere never trips the stall
 * watch, and that is exactly the shape of "the engine renders but the title
 * waits forever".  Touch /tmp/lunaria-threads and the next frame says what
 * every guest thread is doing.  Polled from the pump rather than raised by a
 * signal because the dump is not async-signal-safe — the handler route took
 * the process down instead of printing. */
int arm_exec_il2cpp_symbols(const char *path);
int arm_exec_wv_probe(void);

#ifndef _WIN32
_Static_assert(ATOMIC_BOOL_LOCK_FREE == 2,"diagnostic signal flag must be lock-free");
static atomic_bool thread_dump_pending;
static void thread_dump_signal(int sig)
{
  (void)sig;
  atomic_store_explicit(&thread_dump_pending,true,memory_order_relaxed);
}
#endif

static void thread_dump_request_tick(void)
{
  static int every;
  if (++every < 30) return;   /* ~twice a second at 60 fps */
  every = 0;
  /* /tmp/lunaria-threads.<pid> names one process when several run; the
   * bare name is whichever process polls it first. */
  char own[64];
  snprintf(own, sizeof own, "/tmp/lunaria-threads.%d", (int)getpid());
  /* /tmp/lunaria-il2cpp-syms.<pid> names one process, like the thread dump's. */
  char own_syms[80];
  snprintf(own_syms, sizeof own_syms, "/tmp/lunaria-il2cpp-syms.%d", (int)getpid());
  if (access(own_syms, F_OK) == 0 || access("/tmp/lunaria-il2cpp-syms", F_OK) == 0) {
    if (unlink(own_syms)) unlink("/tmp/lunaria-il2cpp-syms");
    const int rc = arm_exec_il2cpp_symbols("/tmp/lunaria-il2cpp-syms.txt");
    if (rc) fprintf(stderr, "[il2cpp-syms] failed (%d)\n", rc);
    return;
  }
  if (access("/tmp/lunaria-wv-probe", F_OK) == 0) {
    unlink("/tmp/lunaria-wv-probe");
    const int rc = arm_exec_wv_probe();
    if (rc) fprintf(stderr, "[wv-probe] failed (%d)\n", rc);
    return;
  }
  bool requested=false;
#ifndef _WIN32
  requested=atomic_exchange_explicit(&thread_dump_pending,false,memory_order_relaxed);
#endif
  if (!requested) {
    if (access(own, F_OK) == 0) unlink(own);
    else if (access("/tmp/lunaria-threads", F_OK) == 0) unlink("/tmp/lunaria-threads");
    else return;
  }
  fprintf(stderr, "[threads] dump requested\n");
  arm64_exec_svc_ring_dump();
}

static void svc_dump_handler(int sig) {
  (void)sig;
  if (g_dump_arm64)
    arm64_exec_svc_ring_dump();
  else
    arm_exec_svc_ring_dump();
}

/* A signal handler cannot safely walk the scheduler, allocate C++ containers
 * or print the resulting thread dump.  In particular, firing SIGALRM during
 * UE startup used to stop every guest thread at the 30 second mark while the
 * diagnostic traversed mutable state.  Keep the historical alarm available
 * for explicit debugging, but never inject it into a normal Android run.
 * The normal-runtime diagnostic is /tmp/lunaria-threads, consumed by
 * thread_dump_request_tick() above. */
#ifdef _WIN32
static void *unsafe_alarm_thread(void *value)
{
  uintptr_t seconds = (uintptr_t)value;
  while (seconds--) Sleep(1000);
  svc_dump_handler(0);
  return NULL;
}
#endif
static void schedule_unsafe_alarm_dump(void)
{
  const char *value = getenv("LUNARIA_UNSAFE_ALARM_DUMP_S");
  char *end = NULL;
  long seconds;

  if (!value || !*value) return;
  errno = 0;
  seconds = strtol(value, &end, 10);
  if (errno || end == value || *end || seconds <= 0 || (unsigned long)seconds > UINT_MAX) {
    fprintf(stderr, "[loader] ignoring invalid "
                    "LUNARIA_UNSAFE_ALARM_DUMP_S=%s\n", value);
    return;
  }
#ifdef _WIN32
  pthread_t worker;
  int error = pthread_create(&worker, NULL, unsafe_alarm_thread, (void *)(uintptr_t)seconds);
  if (error) fprintf(stderr, "[loader] diagnostic timer: %s\n", strerror(error));
  else pthread_detach(worker);
#else
  signal(SIGALRM, svc_dump_handler);
  alarm((unsigned int)seconds);
#endif
}

/* libmono.so @ 0x20000000: mono_defaults struct and key fields */
static uint32_t mono_export_call(const char *sym)
{
  uint32_t va = arm_exec_lookup_export(sym);
  return va ? (uint32_t)arm_exec_call(va, 0, 0, 0, 0) : 0u;
}

static void dump_mono_defaults(const char *when)
{
  if (!getenv("LUNARIA_TRACE_MONO")) return;
  uint32_t base = arm_exec_lookup_export("mono_defaults");
  uint32_t corlib_fn = mono_export_call("mono_get_corlib");
  uint32_t object_fn = mono_export_call("mono_get_object_class");
  uint32_t root_fn  = mono_export_call("mono_get_root_domain");
  uint32_t corlib_asm = mono_export_call("mono_unity_assembly_get_mscorlib");
  if (base) {
    fprintf(stderr,
            "[mono] %s: defaults@%#x corlib=%#x object=%#x void=%#x byte=%#x int32=%#x string=%#x\n",
            when, base,
            arm_exec_read32(base + 0x00u),
            arm_exec_read32(base + 0x04u),
            arm_exec_read32(base + 0x0cu),
            arm_exec_read32(base + 0x08u),
            arm_exec_read32(base + 0x20u),
            arm_exec_read32(base + 0x44u));
  } else {
    fprintf(stderr, "[mono] %s: mono_defaults symbol not found\n", when);
  }
  fprintf(stderr, "[mono] %s: mono_get_corlib()=%#x mono_get_object_class()=%#x mono_get_root_domain()=%#x mono_unity_assembly_get_mscorlib()=%#x\n",
          when, corlib_fn, object_fn, root_fn, corlib_asm);
}

static int
run_jni_game(struct jvm *jvm)
{
  // Works only with unity libs for now
  // XXX: What this basically is that, we port the Java bits to C
  // XXX: This will become unneccessary as we make dalvik interpreter

  struct {
    union {
      void *ptr;
      void (*fun)(JNIEnv*, jobject, jobject);
    } native_init_jni;

    union {
      void *ptr;
      void (*fun)(JNIEnv*, jobject);
    } native_done;

    union {
      void *ptr;
      void (*fun)(JNIEnv*, jobject, jstring);
    } native_file;

    union {
      void *ptr;
      jboolean (*fun)(JNIEnv*, jobject);
    } native_pause;

    union {
      void *ptr;
      void (*fun)(JNIEnv*, jobject, jint, jobject);
    } native_recreate_gfx_state;

    union {
      void *ptr;
      jboolean (*fun)(JNIEnv*, jobject);
    } native_render;

    union {
      void *ptr;
      void (*fun)(JNIEnv*, jobject);
    } native_resume;

    union {
      void *ptr;
      void (*fun)(JNIEnv*, jobject, jboolean);
    } native_focus_changed;

    union {
      void *ptr;
      void (*fun)(JNIEnv*, jobject, jstring);
    } native_set_input_string;

    union {
      void *ptr;
      void (*fun)(JNIEnv*, jobject);
    } native_soft_input_closed;

    union {
      void *ptr;
      void (*fun)(JNIEnv*, jobject, jboolean);
    } native_set_input_canceled;

    union {
      void *ptr;
      void (*fun)(JNIEnv*, jobject, jobject);
    } native_init_www;

    union {
      void *ptr;
      void (*fun)(JNIEnv*, jobject, jobject);
    } native_init_web_request;

    union {
      void *ptr;
      void (*fun)(JNIEnv*, jobject, jlong);
    } native_add_vsync_time;

    union {
      void *ptr;
      void (*fun)(JNIEnv*, jobject, jboolean);
    } native_forward_events_to_dalvik;

    union {
      void *ptr;
      void (*fun)(JNIEnv*, jobject, jobject);
    } native_inject_event;
  } unity;

  static const char *unity_player_class = "com.unity3d.player.UnityPlayer";
  unity.native_init_jni.ptr = jvm_get_native_method(jvm, unity_player_class, "initJni");
  unity.native_done.ptr = jvm_get_native_method(jvm, unity_player_class, "nativeDone");
  unity.native_file.ptr = jvm_get_native_method(jvm, unity_player_class, "nativeFile");
  unity.native_pause.ptr = jvm_get_native_method(jvm, unity_player_class, "nativePause");
  unity.native_recreate_gfx_state.ptr = jvm_get_native_method(jvm, unity_player_class, "nativeRecreateGfxState");
  unity.native_render.ptr = jvm_get_native_method(jvm, unity_player_class, "nativeRender");
  unity.native_resume.ptr = jvm_get_native_method(jvm, unity_player_class, "nativeResume");
  unity.native_focus_changed.ptr = jvm_get_native_method(jvm, unity_player_class, "nativeFocusChanged");
  unity.native_set_input_string.ptr = jvm_get_native_method(jvm, unity_player_class, "nativeSetInputString");
  unity.native_soft_input_closed.ptr = jvm_get_native_method(jvm, unity_player_class, "nativeSoftInputClosed");
  unity.native_set_input_canceled.ptr = jvm_get_native_method(jvm, unity_player_class, "nativeSetInputCanceled");
  unity.native_init_www.ptr = jvm_get_native_method(jvm, unity_player_class, "nativeInitWWW");
  unity.native_init_web_request.ptr = jvm_get_native_method(jvm, unity_player_class, "nativeInitWebRequest");
  unity.native_add_vsync_time.ptr = jvm_get_native_method(jvm, unity_player_class, "nativeAddVSyncTime");
  unity.native_forward_events_to_dalvik.ptr = jvm_get_native_method(jvm, unity_player_class, "nativeForwardEventsToDalvik");
  unity.native_inject_event.ptr = jvm_get_native_method(jvm, unity_player_class, "nativeInjectEvent");

  if (!unity.native_init_jni.ptr) {
    warnx("not a unity jni lib");
    return EXIT_FAILURE;
  }

  const jobject context = jvm->native.AllocObject(&jvm->env, jvm->native.FindClass(&jvm->env, "android/app/Activity"));

  if (unity.native_file.ptr) {
    const char *apk = lunaria_apk_mount_path();
    if (apk && *apk)
      unity.native_file.fun(&jvm->env, context, jvm->env->NewStringUTF(&jvm->env, apk));

    DIR *dir;
    const char *obb_dir = getenv("ANDROID_EXTERNAL_OBB_DIR");
    if (obb_dir && (dir = opendir(obb_dir))) {
      for (struct dirent *d; (d = readdir(dir));) {
        if (luna_streq(d->d_name, ".") || luna_streq(d->d_name, ".."))
          continue;

        char path[4096];
        snprintf(path, sizeof(path), "%s/%s", obb_dir, d->d_name);
        unity.native_file.fun(&jvm->env, context, jvm->env->NewStringUTF(&jvm->env, path));
      }
    }
  }

  unity.native_init_jni.fun(&jvm->env, context, context);

  // unity.native_forward_events_to_dalvik.fun(&jvm->env, context, true);
  if (unity.native_init_www.ptr)
    unity.native_init_www.fun(&jvm->env, context, jvm->env->FindClass(&jvm->env, "com/unity3d/player/WWW"));
  if (unity.native_init_web_request.ptr)
    unity.native_init_web_request.fun(&jvm->env, context, jvm->env->FindClass(&jvm->env, "com/unity3d/player/UnityWebRequest"));
  unity.native_recreate_gfx_state.fun(&jvm->env, context, 0, context);
  unity.native_focus_changed.fun(&jvm->env, context, true);
  unity.native_resume.fun(&jvm->env, context);
  unity.native_done.fun(&jvm->env, context);
  // unity.native_add_vsync_time.fun(&jvm->env, context, 0);

  while (unity.native_render.fun(&jvm->env, context)) {
    static int i = 0;
    if (++i >= 10) {
      unity.native_inject_event.fun(&jvm->env, context, jvm->native.AllocObject(&jvm->env, jvm->native.FindClass(&jvm->env, "android/view/MotionEvent")));
      i = 0;
    }
  }

  return EXIT_SUCCESS;
}

/* --- host frame pump pacing ----------------------------------------------
 *
 * The pump has two jobs: present at a steady rate, and service host window
 * events.  Running the guest is the cooperative scheduler's job.  The loops
 * below used to conflate the two — one scheduler pass, then a flat
 * usleep(16000) — and a pass ends as soon as every runnable thread has had its
 * slice, which during loading is a fraction of a millisecond.  Measured on a
 * Cross Worlds startup, guest code ran 114 ms out of 6.7 s of wall time: the
 * emulator was idle 98% of the time and everything before the first frame took
 * roughly fifty times longer than the work in it warrants.
 *
 * A device runs the engine threads continuously between vsyncs, so do the
 * same: keep scheduling until the frame budget is spent, and sleep out the
 * remainder only when a pass executed no guest code at all — that is, when
 * every guest thread is parked on a cond/futex/mutex/fd and there is genuinely
 * nothing to run.
 */
static uint64_t
pump_now_us(void)
{
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (uint64_t)ts.tv_sec * 1000000ull + (uint64_t)ts.tv_nsec / 1000ull;
}

/* The Android side of one turn of the main loop: what the framework does on
 * the main thread every frame regardless of which engine the app runs.  Every
 * pump loop calls it once per frame, the engine-specific ones included — the
 * Unity loops used to skip it, so Handler/Choreographer callbacks ran only
 * when Unity happened to call into Java, apply()'d preferences never reached
 * the disk (the account a login stored was gone next launch), and typed text
 * waited for the guest to call Java before the input method saw it. */
/* ActivityManager-side transport. Each remote process gets its own exec VM;
 * creation is accepted before Android delivers the component lifecycle. */
static struct luna_process_pool *g_component_pool;
static int component_submit(void *user,const char *process,const void *bytes,size_t size)
{
  const unsigned char *message=bytes;
  if(size<8 || memcmp(message,"LSV1",4))return -EINVAL;
  if(message[4]!=1)
    return luna_process_pool_send_existing(user,process,bytes,size);
  uint32_t pid=0;
  int rc=luna_process_pool_send(user,process,bytes,size,&pid);
  if(!rc)fprintf(stderr,"[service-broker] accepted start for %s pid=%u\n",process,pid);
  return rc;
}
/* Other installed packages that run as component hosts (Play Store, Play
 * services): one lazily-created pool per package, each exec'ing the launcher
 * with --service-host on that package's installed APK. */
#define NAME_MAX_WRAPPED 200
static struct luna_process_channel *g_service_channel;   /* a host's link to its parent */
#define PACKAGE_POOL_MAX 8
static struct {
  char *package, *services, *providers;
  char process[512];
  struct luna_process_pool *pool;
} g_package_pools[PACKAGE_POOL_MAX];
#if defined(__GLIBC__) && defined(__linux__)
/* dlopen reuses an image by inode. Give each Android process a private
 * instance of the component library, while sharing the host's libc, TLS,
 * graphics drivers and pthread runtime. No guest code is loaded here. */
static int resident_component(int fd, uint32_t endpoint, char **env,
                              const char *apk, const char *profile)
{
  Dl_info info;
  char path[PATH_MAX];
  int source = -1, image = -1;
  if (!dladdr(dlsym(RTLD_DEFAULT, "luna_process_pool_set_runtime"), &info)) goto fail;
  const char *slash = strrchr(info.dli_fname, '/');
  if (!slash || snprintf(path, sizeof path, "%.*s/liblunaria_component.so",
      (int)(slash-info.dli_fname), info.dli_fname) >= (int)sizeof path) goto fail;
  source = open(path, O_RDONLY | O_CLOEXEC);
  if (source < 0) goto fail;
  image = memfd_create("lunaria-component", MFD_CLOEXEC);
  if (image < 0) goto fail;
  for (;;) {
    ssize_t n = sendfile(image, source, NULL, 1u << 24);
    if (!n) break;
    if (n < 0 && errno != EINTR) goto fail;
  }
  close(source);
  source = -1;
  snprintf(path, sizeof path, "/proc/self/fd/%d", image);
  void *module = dlopen(path, RTLD_NOW | RTLD_LOCAL);
  int (*entry)(int, uint32_t, char **, const char *, const char *, void *) = NULL;
  if (module) {
    void *symbol = dlsym(module, "luna_component_main");
    memcpy(&entry, &symbol, sizeof entry);
  }
  if (!entry) {
    fprintf(stderr, "[component] load: %s\n", dlerror());
    if (module) dlclose(module);
    goto fail;
  }
  /* Keep the image descriptor unique while the dynamic linker caches
   * its path. JNI workers can outlive the service main Looper. */
  return entry(fd, endpoint, env, apk, profile, module);
fail:
  fprintf(stderr, "[component] cannot start VM: %s\n", strerror(errno));
  if (source >= 0) close(source);
  if (image >= 0) close(image);
  close(fd);
  return EXIT_FAILURE;
}
#endif

static struct luna_process_pool *package_pool(const char *package)
{
  if(g_service_channel)return NULL;   /* only the owner of the pools starts hosts */
  if(!luna_google_services_enabled() &&
     (luna_streq(package, "com.google.android.gms") || luna_streq(package, "com.android.vending") ||
      luna_streq(package, "com.google.android.gsf")))return NULL;
  for(int i=0; i<PACKAGE_POOL_MAX; ++i)
    if(g_package_pools[i].package && !strcmp(g_package_pools[i].package,package))return g_package_pools[i].pool;
  int slot=-1;
  for(int i=0; i<PACKAGE_POOL_MAX; ++i)if(!g_package_pools[i].package) {
      slot=i;
      break;
    }
  if(slot<0)return NULL;
  struct lunaria_android_package record;
  char host[4096],executable[4096];
  if(!lunaria_android_package_find(package,&record) || !record.source_dir)return NULL;
  if(luna_apk_system_archive(package,host,sizeof host) &&
      !arm_exec_map_guest_path(record.source_dir,host,sizeof host))return NULL;
  if(luna_os_executable_path(executable,sizeof executable)<0)return NULL;
  char *services=NULL,*providers=NULL,process[512];
  if(luna_apk_service_manifest(host,&services,&providers,process,sizeof process))return NULL;
  /* Guest pid ranges of each host start above the application's own pool. */
  struct luna_process_pool *pool=luna_process_pool_open_host(executable,host,(uint32_t)record.uid,811,600000u+(uint32_t)slot*65536u);
  if(!pool) {
    free(services);
    free(providers);
    fprintf(stderr,"[binder] cannot host %s: %s\n",package,strerror(errno));
    return NULL;
  }
  const char *owner=getenv("ANDROID_PACKAGE_NAME");
  const char *profile=owner && !strcmp(owner,package) ? getenv("LUNARIA_PROFILE") :
                      (luna_streq(package, "com.google.android.gms") || luna_streq(package, "com.android.vending") ||
                       luna_streq(package, "com.google.android.gsf")) ? luna_google_profile_current() : "default";
  if(luna_process_pool_set_profile(pool,profile && *profile ? profile : "default")) {
    free(services);
    free(providers);
    luna_process_pool_close(pool);
    return NULL;
  }
#if defined(__GLIBC__) && defined(__linux__)
  if (luna_streq(package,"com.google.android.gms") || luna_streq(package,"com.google.android.gsf") ||
      luna_streq(package,"com.android.vending"))
    luna_process_pool_set_runtime(pool, resident_component);
#endif
  g_package_pools[slot].services=services;
  g_package_pools[slot].providers=providers;
  snprintf(g_package_pools[slot].process,sizeof g_package_pools[slot].process,"%s",process);
  g_package_pools[slot].package=strdup(package);
  g_package_pools[slot].pool=pool;
  return pool;
}
static uint32_t binder_route_u32(const unsigned char *p)
{
  return (uint32_t)p[0]|(uint32_t)p[1]<<8|(uint32_t)p[2]<<16|(uint32_t)p[3]<<24;
}
static int binder_route_body(const unsigned char *m,size_t size,const unsigned char **body,size_t *length)
{
  if(size<24)return -EPROTO;
  size_t pn=binder_route_u32(m+16);
  if(pn>size-24)return -EPROTO;
  size_t an=binder_route_u32(m+20+pn);
  if(an>size-24-pn)return -EPROTO;
  *body=m+24+pn+an;
  *length=size-24-pn-an;
  return 0;
}

/* Resolve an incoming bind against the destination APK, before starting a VM.
 * The service table is parsed once per package; its process names are already
 * expanded from the manifest's application defaults and :private names. */
static int binder_service_process(const char *package,const char *table,
                                  const void *bytes,size_t size,char *out,size_t cap)
{
  const unsigned char *body=NULL;
  size_t length=0;
  int decoded=binder_route_body(bytes,size,&body,&length);
  if(decoded)return decoded;
  struct dvm *vm=dvm_jni_vm();
  unsigned cookie=dvm_gil_enter_from_guest(vm);
  int operation=0;
  uint32_t intent=0;
  int result=dvm_service_unpack(vm,body,length,&operation,&intent);
  if(!result && operation!=3)result=-EPROTO;
  union dvm_value component= {0},cls= {0},action= {0};
  if(!result) {
    (dvm_get_field)(vm,intent,"component","Landroid/content/ComponentName;",&component);
    if(component.l)(dvm_get_field)(vm,component.l,"cls","Ljava/lang/String;",&cls);
    (dvm_get_field)(vm,intent,"action","Ljava/lang/String;",&action);
    const char *name=cls.l ? dvm_string_utf8(vm,cls.l) : NULL;
    const char *act=action.l ? dvm_string_utf8(vm,action.l) : NULL;
    char full[512];
    int n=name ? snprintf(full,sizeof full,"%s%s",*name=='.' ? package : "",name) : 0;
    result=n<0 || (size_t)n>=sizeof full ? -ENAMETOOLONG : -ENOENT;
    if(name)for(char *p=full; *p; ++p)if(*p=='/')*p='.';
    char *rows=strdup(table ? table : ""),*scan=rows,*row;
    if(!rows)result=-ENOMEM;
    while(rows && (row=luna_strsep(&scan,";"))) {
      char *service=luna_strsep(&row,"|"),*enabled=luna_strsep(&row,"|");
      (void)luna_strsep(&row,"|");
      char *actions=luna_strsep(&row,"|"),*item;
      if(!service || !enabled || !atoi(enabled) || !actions || !row || !*row)continue;
      bool match=name && n>=0 && (size_t)n<sizeof full && !strcmp(service,full);
      while(!name && act && (item=luna_strsep(&actions,",")))if(!strcmp(item,act))match=true;
      if(!match)continue;
      n=snprintf(out,cap,"%s",row);
      result=n<0 || (size_t)n>=cap ? -ENAMETOOLONG : 0;
      break;
    }
    free(rows);
  }
  dvm_gil_leave_to_guest(vm,cookie);
  return result;
}
static int binder_provider_process(const char *package,const char *table,
                                   const void *bytes,size_t size,char *out,size_t cap)
{
  const unsigned char *body=NULL;
  size_t length=0;
  int rc=binder_route_body(bytes,size,&body,&length);
  if(rc)return rc;
  if(length<8)return -EPROTO;
  size_t n=binder_route_u32(body+4);
  if(n>length-8 || n<10 || memcmp(body+8,"content://",10))return -EPROTO;
  const char *authority=(const char *)body+18;
  size_t count=0;
  while(count<n-10 && authority[count]!='/' && authority[count]!='?' && authority[count]!='#')++count;
  char name[256];
  if(!count || count>=sizeof name || memchr(authority,0,count))return -EPROTO;
  memcpy(name,authority,count);
  name[count]=0;
  struct luna_providers providers;
  rc=luna_providers_open(&providers,table,package);
  if(rc)return rc;
  rc=-ENOENT;
  for(size_t i=0; i<providers.count; ++i) {
    const struct luna_provider *p=&providers.items[i];
    if(!p->enabled || !luna_provider_authority(p,name))continue;
    int written=snprintf(out,cap,"%s",p->process);
    rc=written<0 || (size_t)written>=cap ? -ENAMETOOLONG : 0;
    break;
  }
  luna_providers_close(&providers);
  return rc;
}
/* ActivityManager admission is synchronous; lifecycle work is serialized on
 * the broker's main thread. In particular onPause may itself start an Activity
 * without waiting for its own lifecycle callback to return. */
struct activity_command {
  struct activity_command *next;
  char *package;
  char process[512];
  unsigned char *message;
  size_t size;
  uint32_t source,seq,destination,previous,serial;
  int phase,status;
  uint64_t deadline;
};
static pthread_mutex_t activity_lock=PTHREAD_MUTEX_INITIALIZER;
static struct activity_command *activity_head,*activity_tail,*activity_current;
static unsigned activity_queued;
static uint32_t activity_serial,activity_stack[32];
static int activity_depth;
static atomic_uint activity_focused;
static uint32_t activity_closed[32];
static unsigned activity_nclosed;
static uint32_t activity_visible[32];
static unsigned activity_nvisible;
static void activity_put(unsigned char *p,uint32_t v)
{
  for(unsigned i=0;i<4;++i)p[i]=(unsigned char)(v>>(8*i));
}
static int activity_send_host(uint32_t pid,const void *bytes,size_t size)
{
  if(pid==(uint32_t)getpid())return dvm_binder_receive(dvm_jni_vm(),NULL,bytes,size) ? 0 : -EPROTO;
  for(int i=0;i<PACKAGE_POOL_MAX;++i) {
    if(!g_package_pools[i].pool)continue;
    int rc=luna_process_pool_send_to_host(g_package_pools[i].pool,pid,bytes,size);
    if(rc!=-ESRCH)return rc;
  }
  return g_component_pool ? luna_process_pool_send_to_host(g_component_pool,pid,bytes,size) : -ESRCH;
}
static bool activity_forward_key(int key)
{
  uint32_t focused=atomic_load(&activity_focused);
  if(!focused || focused==(uint32_t)getpid())return false;
  unsigned char message[20]={'L','A','K','1'};
  activity_put(message+8,(uint32_t)key);
  for(unsigned action=0;action<2;++action) {
    activity_put(message+4,action);
    (void)activity_send_host(focused,message,sizeof message);
  }
  return true;
}
static bool activity_forward_touch(const ArmExecTouchEvent *touch)
{
  uint32_t focused=atomic_load(&activity_focused);
  if(!focused || focused==(uint32_t)getpid())return false;
  if(touch->pointer_count<0 || touch->pointer_count>LUNA_TOUCH_MAX)return true;
  unsigned char message[36+12*LUNA_TOUCH_MAX]={'L','A','T','1'};
  activity_put(message+4,(uint32_t)touch->action);
  for(unsigned j=0;j<8;++j) {
    message[8+j]=(unsigned char)((uint64_t)touch->event_ms>>(8*j));
    message[16+j]=(unsigned char)((uint64_t)touch->down_ms>>(8*j));
  }
  activity_put(message+24,(uint32_t)touch->pointer_count);
  uint32_t bits;
  memcpy(&bits,&touch->x,4);activity_put(message+28,bits);
  memcpy(&bits,&touch->y,4);activity_put(message+32,bits);
  for(int i=0;i<touch->pointer_count;++i) {
    activity_put(message+36+12*i,(uint32_t)touch->pointers[i].id);
    memcpy(&bits,&touch->pointers[i].x,4);activity_put(message+40+12*i,bits);
    memcpy(&bits,&touch->pointers[i].y,4);activity_put(message+44+12*i,bits);
  }
  (void)activity_send_host(focused,message,36+12*(size_t)touch->pointer_count);
  return true;
}
static void activity_reply(uint32_t pid,uint32_t seq,int status)
{
  unsigned char reply[36]={ 'L','B','R','1' };
  activity_put(reply+4,(uint32_t)getpid()); activity_put(reply+8,seq);
  activity_put(reply+12,1000); activity_put(reply+24,(uint32_t)status);
  (void)activity_send_host(pid,reply,sizeof reply);
}
static int activity_route(const char *package,const unsigned char *message,size_t size,char *process,size_t cap)
{
  const unsigned char *body=NULL; size_t length=0;
  if(binder_route_body(message,size,&body,&length) || length<16)return -EINVAL;
  /* body: component length, token, calling-activity class length, intent length, then the three. */
  size_t cn=binder_route_u32(body),kn=binder_route_u32(body+8),pn=binder_route_u32(body+12);
  if(!cn || cn>511 || kn>255 || cn+kn>length-16 || pn!=length-16-cn-kn || memchr(body+16,0,cn))return -EINVAL;
  char component[512]; memcpy(component,body+16,cn); component[cn]=0;
  struct lunaria_android_package record;
  if(!lunaria_android_package_find(package,&record))return -ENOENT;
  const char *self=getenv("ANDROID_PACKAGE_NAME"),*table=NULL;
  char host[4096],*rows=NULL,*filters=NULL;
  if(self && !strcmp(self,package))table=getenv("ANDROID_ACTIVITIES");
  else {
    const char *path=record.source_dir ? arm_exec_map_guest_path(record.source_dir,host,sizeof host) : NULL;
    if(!path || luna_apk_activity_manifest(path,package,&rows,&filters))return -ENOENT;
    table=rows;
  }
  char *copy=strdup(table ? table : "");
  int rc=copy ? -ENOENT : -ENOMEM;
  for(char *p=copy,*row;p && (row=luna_strsep(&p,"\n"));) {
    char *name=luna_strsep(&row,"|"),*target=luna_strsep(&row,"|");
    char *enabled=luna_strsep(&row,"|"),*exported=luna_strsep(&row,"|"),*proc=luna_strsep(&row,"|");
    (void)target;
    if(!enabled || !atoi(enabled) || strcmp(name,component))continue;
    if(binder_route_u32(message+12)!=(uint32_t)record.uid && (!exported || !atoi(exported))) { rc=-EACCES; break; }
    int n=snprintf(process,cap,"%s",proc && *proc ? proc : package);
    rc=n<0 || (size_t)n>=cap ? -ENAMETOOLONG : 0;
    break;
  }
  free(copy);free(rows);free(filters);
  return rc;
}
static int activity_enqueue(const char *package,const void *bytes,size_t size)
{
  if(!package || size<24 || size>LUNA_PROCESS_MESSAGE_MAX)return -EINVAL;
  struct activity_command *command=calloc(1,sizeof *command);
  if(!command)return -ENOMEM;
  int rc=activity_route(package,bytes,size,command->process,sizeof command->process);
  if(rc) { free(command);return rc; }
  command->package=strdup(package);command->message=malloc(size);command->size=size;
  if(!command->package || !command->message) { free(command->package);free(command->message);free(command);return -ENOMEM; }
  memcpy(command->message,bytes,size);
  command->source=binder_route_u32((const unsigned char *)bytes+4);
  command->seq=binder_route_u32((const unsigned char *)bytes+8);
  pthread_mutex_lock(&activity_lock);
  if(activity_queued>=32) {
    pthread_mutex_unlock(&activity_lock);
    free(command->package);free(command->message);free(command);return -EAGAIN;
  }
  if(activity_tail)activity_tail->next=command;else activity_head=command;
  activity_tail=command;++activity_queued;
  pthread_mutex_unlock(&activity_lock);
  /* The queued command may be taken by another main-loop turn immediately. */
  activity_reply(binder_route_u32((const unsigned char *)bytes+4),binder_route_u32((const unsigned char *)bytes+8),0);
  return 0;
}
static void activity_process_closed(uint32_t host)
{
  if(!host)return;
  pthread_mutex_lock(&activity_lock);
  if(activity_nclosed<32)activity_closed[activity_nclosed++]=host;
  if(activity_current) {
    if(activity_current->phase==-1 && activity_current->previous==host)activity_current->phase=1;
    if(activity_current->phase==2 && activity_current->destination==host) {
      activity_current->status=-EPIPE;activity_current->phase=3;
    }
  }
  pthread_mutex_unlock(&activity_lock);
}
static void activity_observe_reply(const unsigned char *message,size_t size,uint32_t target)
{
  if(size<24 || memcmp(message,"LBR1",4))return;
  const unsigned char *body=NULL;size_t length=0;
  if(binder_route_body(message,size,&body,&length) || length<12)return;
  pthread_mutex_lock(&activity_lock);
  struct activity_command *c=activity_current;
  if(c && c->phase==2 && c->source==target && c->seq==binder_route_u32(message+8) &&
      (!c->destination || c->destination==binder_route_u32(message+4))) {
    c->status=(int32_t)binder_route_u32(body);c->phase=3;
  }
  pthread_mutex_unlock(&activity_lock);
}
/* mode: 0=stop/hidden, 1=restart/resume, 2=pause before the new window. */
static void activity_set_foreground(uint32_t pid,int mode,uint32_t serial)
{
  if(pid==(uint32_t)getpid()) {
    if(mode==2)dvm_activity_pause(dvm_jni_vm());
    else { dvm_activity_foreground(dvm_jni_vm(),mode==1);arm_exec_host_window_visible(mode==1); }
    if(mode==2) {
      pthread_mutex_lock(&activity_lock);
      if(activity_current && activity_current->serial==serial)activity_current->phase=1;
      pthread_mutex_unlock(&activity_lock);
    }
  } else {
    unsigned char message[12]={'L','A','F','1'};
    activity_put(message+4,serial);activity_put(message+8,(uint32_t)mode);
    if(activity_send_host(pid,message,sizeof message)<0 && mode==2) {
      pthread_mutex_lock(&activity_lock);
      if(activity_current && activity_current->serial==serial)activity_current->phase=1;
      pthread_mutex_unlock(&activity_lock);
    }
  }
}
static void activity_broker_tick(void)
{
  if(!dvm_on_main_thread())return;
  if(!activity_depth) { activity_stack[activity_depth++]=(uint32_t)getpid();atomic_store(&activity_focused,(uint32_t)getpid()); }
  /* Death / last-window notifications can arrive on a Binder pumping thread. */
  pthread_mutex_lock(&activity_lock);
  uint32_t closed[32];unsigned count=activity_current ? 0 : activity_nclosed;
  memcpy(closed,activity_closed,count*sizeof *closed);
  if(count)activity_nclosed=0;
  pthread_mutex_unlock(&activity_lock);
  for(unsigned k=0;k<count;++k) {
    uint32_t previous=activity_stack[activity_depth-1];
    for(int i=activity_depth;i-->1;)if(activity_stack[i]==closed[k]) {
      memmove(activity_stack+i,activity_stack+i+1,(size_t)(--activity_depth-i)*sizeof *activity_stack);
    }
    pthread_mutex_lock(&activity_lock);
    bool successor=activity_head!=NULL;
    pthread_mutex_unlock(&activity_lock);
    if(previous!=activity_stack[activity_depth-1] && !successor) {
      atomic_store(&activity_focused,activity_stack[activity_depth-1]);
      activity_set_foreground(activity_stack[activity_depth-1],true,0);
    }
  }
  pthread_mutex_lock(&activity_lock);
  if(!activity_current && activity_head) {
    activity_current=activity_head;activity_head=activity_head->next;
    if(!activity_head)activity_tail=NULL;
    --activity_queued;
    activity_current->previous=activity_stack[activity_depth-1];
    activity_current->serial=++activity_serial;
    activity_current->phase=-1;
    activity_current->deadline=pump_now_us()+15000000u;
  }
  if(activity_current && activity_current->phase!=3 && pump_now_us()>activity_current->deadline) {
    activity_current->status=-ETIMEDOUT;activity_current->phase=3;
  }
  struct activity_command *c=activity_current;
  int phase=c ? c->phase : -2;
  pthread_mutex_unlock(&activity_lock);
  if(!c) {
    uint32_t visible[32];unsigned n=0;
    pthread_mutex_lock(&activity_lock);
    n=activity_nvisible;memcpy(visible,activity_visible,n*sizeof *visible);activity_nvisible=0;
    pthread_mutex_unlock(&activity_lock);
    for(unsigned k=0;k<n;++k)if(activity_depth>1 && visible[k]==activity_stack[activity_depth-1])
      activity_set_foreground(activity_stack[activity_depth-2],0,0);
    return;
  }
  if(phase==-1) { activity_set_foreground(c->previous,2,c->serial);return; }
  if(phase==1) {
    const char *self=getenv("ANDROID_PACKAGE_NAME");
    bool own=self && !strcmp(self,c->package);
    struct luna_process_pool *pool=own ? g_component_pool : package_pool(c->package);
    uint32_t guest=0;
    pthread_mutex_lock(&activity_lock);c->phase=2;pthread_mutex_unlock(&activity_lock);
    int rc=pool ? luna_process_pool_send(pool,c->process,c->message,c->size,&guest) : -ENOENT;
    pthread_mutex_lock(&activity_lock);
    c->destination=rc ? 0 : luna_process_pool_host_pid(pool,c->process);
    if(rc) {c->status=rc;c->phase=3;}
    pthread_mutex_unlock(&activity_lock);
    return;
  }
  if(phase==3) {
    if(!c->status && c->destination) {
      if(activity_depth==32) {
        /* Keep the foreground entry and root when the bounded history fills. */
        memmove(activity_stack+1,activity_stack+2,30*sizeof *activity_stack);--activity_depth;
      }
      if(activity_stack[activity_depth-1]!=c->destination)activity_stack[activity_depth++]=c->destination;
      atomic_store(&activity_focused,c->destination);
      luna_overlay_google_activity(c->package,true);
    } else {
      activity_set_foreground(c->previous,true,0);
      luna_overlay_google_activity(c->package,false);
      fprintf(stderr,"[activity-broker] destination rejected launch: %s\n",strerror(-c->status));
    }
    pthread_mutex_lock(&activity_lock);activity_current=NULL;pthread_mutex_unlock(&activity_lock);
    free(c->package);free(c->message);free(c);
  }
}

/* The Binder transport.  A parent addresses a child by package name; a child
 * has only its parent, reached through its control channel (peer == NULL). */
/* A host never starts another host: every message for a package goes up to the
 * process that owns the pools, wrapped with the destination ("LBF1", length,
 * name), and that process delivers it.  One host per package, whoever asks. */
static int binder_transport_send_fds(void *user,const char *peer,const void *bytes,size_t size,const int *fds,size_t nfds)
{
  (void)user;
  if(g_service_channel) {
    if(!peer)return luna_process_channel_send_fds(g_service_channel,bytes,size,fds,nfds);
    const size_t n=strlen(peer);
    unsigned char *wrapped=n<=NAME_MAX_WRAPPED ? malloc(8+n+size) : NULL;
    if(!wrapped)return -ENOMEM;
    memcpy(wrapped,"LBF1",4);
    for(unsigned i=0; i<4; ++i)wrapped[4+i]=(unsigned char)((uint32_t)n>>(i*8));
    memcpy(wrapped+8,peer,n);
    memcpy(wrapped+8+n,bytes,size);
    int rc=luna_process_channel_send_fds(g_service_channel,wrapped,8+n+size,fds,nfds);
    free(wrapped);
    return rc;
  }
  const unsigned char *direct=bytes;
  if(size>=24 && !memcmp(bytes,"LBA1",4)) {
    int rc=activity_enqueue(peer,bytes,size);
    if(rc)activity_reply(binder_route_u32(direct+4),binder_route_u32(direct+8),rc);
    return 0;
  }
  if(size>=8 && !memcmp(direct,"LBD1",4)) {
    uint32_t target=0;
    for(unsigned i=0; i<4; ++i)target|=(uint32_t)direct[4+i]<<(8*i);
    activity_observe_reply(direct+8,size-8,target);
    if(target==(uint32_t)getpid())
      return dvm_binder_receive_fds(dvm_jni_vm(),peer,direct+8,size-8,fds,nfds) ? 0 : -EPROTO;
    for(int i=0; i<PACKAGE_POOL_MAX; ++i) {
      if(!g_package_pools[i].pool)continue;
      int rc=luna_process_pool_send_to_host_fds(g_package_pools[i].pool,target,direct+8,size-8,fds,nfds);
      if(rc!=-ESRCH)return rc;
    }
    return g_component_pool ? luna_process_pool_send_to_host_fds(g_component_pool,target,direct+8,size-8,fds,nfds) : -ESRCH;
  }
  if(!peer)return -ENOTCONN;
  /* Dynamic receivers live in already-running VMs. The broker fans out the
   * immutable Intent snapshot; each VM resolves its registered filters. */
  if(size>=24 && !memcmp(bytes,"LBC1",4)) {
    uint32_t sender=binder_route_u32((const unsigned char *)bytes+4);
    int error=0;
    if(sender!=(uint32_t)getpid())
      (void)dvm_binder_receive_fds(dvm_jni_vm(),peer,bytes,size,fds,nfds);
    for(int i=0; i<PACKAGE_POOL_MAX; ++i) {
      if(!g_package_pools[i].pool)continue;
      int rc=luna_process_pool_publish_fds(g_package_pools[i].pool,sender,bytes,size,fds,nfds);
      if(rc<0 && !error)error=rc;
    }
    if(g_component_pool) {
      int rc=luna_process_pool_publish_fds(g_component_pool,sender,bytes,size,fds,nfds);
      if(rc<0 && !error)error=rc;
    }
    return error;
  }
  const char *self=getenv("ANDROID_PACKAGE_NAME");
  const bool own=self && !strcmp(self,peer);
  const bool bind=size>=4 && !memcmp(bytes,"LBB1",4);
  const bool provider=size>=4 && !memcmp(bytes,"LBQ1",4);
  if(own && (bind || provider)) {
    char process[512];
    int rc=bind ? binder_service_process(peer,getenv("ANDROID_SERVICES"),bytes,size,process,sizeof process) :
           binder_provider_process(peer,getenv("ANDROID_CONTENT_PROVIDERS"),bytes,size,process,sizeof process);
    if(rc)return rc;
    const char *current=getenv("ANDROID_PROCESS_NAME");
    if(current && !strcmp(current,process))
      return dvm_binder_receive_fds(dvm_jni_vm(),peer,bytes,size,fds,nfds) ? 0 : -EPROTO;
    uint32_t pid=0;
    return g_component_pool ? luna_process_pool_send_fds(g_component_pool,process,bytes,size,&pid,fds,nfds) : -ENOTCONN;
  }
  struct luna_process_pool *pool=package_pool(peer);
  if(!pool)return -ENOENT;
  const char *process=peer,*services=NULL,*providers=NULL;
  for(int i=0; i<PACKAGE_POOL_MAX; ++i)if(g_package_pools[i].pool==pool) {
      process=g_package_pools[i].process;
      services=g_package_pools[i].services;
      providers=g_package_pools[i].providers;
      break;
    }
  char target[512];
  if(bind || provider) {
    int rc=bind ? binder_service_process(peer,services,bytes,size,target,sizeof target) :
           binder_provider_process(peer,providers,bytes,size,target,sizeof target);
    if(rc)return rc;
    process=target;
    fprintf(stderr,"[binder] %s process: %s -> %s\n",bind ? "service" : "provider",peer,process);
  }
  /* An answer for a host that has gone away is dropped, not a reason to start it. */
  const unsigned char *magic=bytes;
  if(size>=4 && !memcmp(magic,"LBR1",4) && !luna_process_pool_running(pool,process))return -ECONNREFUSED;
  uint32_t pid=0;
  return luna_process_pool_send_fds(pool,process,bytes,size,&pid,fds,nfds);
}
static int binder_transport_send(void *user,const char *peer,const void *bytes,size_t size)
{
  return binder_transport_send_fds(user,peer,bytes,size,NULL,0);
}
static void component_reply(void *user,const char *name,uint32_t pid,const void *bytes,size_t size)
{
  (void)user;
  size_t nfds=0;
  const int *fds=luna_process_message_fds(&nfds);
  const unsigned char *p=bytes;
  uint32_t host=luna_process_message_host_pid();
  if(size==12 && !memcmp(p,"LAF2",4)) {
    pthread_mutex_lock(&activity_lock);
    if(activity_current && activity_current->phase==-1 && activity_current->previous==host && activity_current->serial==binder_route_u32(p+4))activity_current->phase=1;
    pthread_mutex_unlock(&activity_lock);
    return;
  }
  if(size==8 && !memcmp(p,"LAV1",4)) {
    unsigned state=binder_route_u32(p+4);
    if(!(state&1u) || (state&8u))activity_process_closed(host);
    if(state&2u) {
      pthread_mutex_lock(&activity_lock);
      if(activity_nvisible<32)activity_visible[activity_nvisible++]=host;
      pthread_mutex_unlock(&activity_lock);
    }
    return;
  }
  if(size>=24 && !memcmp(p,"LBR1",4))activity_observe_reply(p,size,(uint32_t)getpid());
  if(size>=8 && !memcmp(p,"LBF1",4)) {
    uint32_t n=0;
    for(unsigned i=0; i<4; ++i)n|=(uint32_t)p[4+i]<<(i*8);
    if(n==0 || n>NAME_MAX_WRAPPED || size<8+(size_t)n) {
      fprintf(stderr,"[service-broker] malformed forward from %s\n",name);
      return;
    }
    char dest[NAME_MAX_WRAPPED+1];
    memcpy(dest,p+8,n);
    dest[n]=0;
    const char *self=getenv("ANDROID_PACKAGE_NAME");
    if(size>=12+(size_t)n && !memcmp(p+8+n,"LBD1",4)) {
      (void)binder_transport_send_fds(NULL,dest,p+8+n,size-8-n,fds,nfds);
      return;
    }
    if(self && !strcmp(dest,self) && memcmp(p+8+n,"LBB1",4) && memcmp(p+8+n,"LBQ1",4) && memcmp(p+8+n,"LBC1",4) && memcmp(p+8+n,"LBA1",4)) {
      (void)dvm_binder_receive(dvm_jni_vm(),NULL,p+8+n,size-8-n);
      return;
    }
    (void)binder_transport_send_fds(NULL,dest,p+8+n,size-8-n,fds,nfds);
    return;
  }
  if(size>=8 && !memcmp(p,"LBD1",4)) {
    (void)binder_transport_send_fds(NULL,name,bytes,size,fds,nfds);
    return;
  }
  if(size>=12 && p[0]=='L' && p[1]=='B') {
    if(!dvm_binder_receive(dvm_jni_vm(),name,bytes,size))
      fprintf(stderr,"[service-broker] unknown Binder message from %s pid=%u\n",name,pid);
    return;
  }
  if(size!=8 || memcmp(p,"LSR1",4)) {
    fprintf(stderr,"[service-broker] invalid reply from %s pid=%u\n",name,pid);
    return;
  }
  uint32_t bits=0;
  for(unsigned i=0; i<4; ++i)bits|=(uint32_t)p[4+i]<<(i*8);
  int64_t status=bits>INT32_MAX ? (int64_t)bits-INT64_C(4294967296) : bits;
  fprintf(stderr,"[service-broker] %s pid=%u lifecycle result=%lld\n",name,pid,(long long)status);
}
static void component_pool_tick(void)
{
  for(int i=0; i<PACKAGE_POOL_MAX; ++i) {
    if(!g_package_pools[i].pool)continue;
    int rc=luna_process_pool_tick(g_package_pools[i].pool,component_reply,g_package_pools[i].pool);
    if(rc<0 && rc!=-EPIPE)fprintf(stderr,"[binder] IPC error from %s: %s\n",g_package_pools[i].package,strerror(-rc));
    char name[512];
    uint32_t pid,host;
    int status;
    while(luna_process_pool_next_exit_host(g_package_pools[i].pool,name,sizeof name,&pid,&host,&status)>0) {
      activity_process_closed(host);
      fprintf(stderr,"[binder] %s pid=%u exited status=%d\n",name,pid,status);
    }
  }
  if(!g_service_channel)activity_broker_tick();
  if(!g_component_pool)return;
  int rc=luna_process_pool_tick(g_component_pool,component_reply,g_component_pool);
  if(rc<0 && rc!=-EPIPE)fprintf(stderr,"[service-broker] IPC error: %s\n",strerror(-rc));
  char name[512];
  uint32_t pid,host;
  int status;
  while(luna_process_pool_next_exit_host(g_component_pool,name,sizeof name,&pid,&host,&status)>0) {
    activity_process_closed(host);
    fprintf(stderr,"[service-broker] %s pid=%u exited status=%d\n",name,pid,status);
  }
}
/* What the pump's thread does between ticks while it waits for an answer: sleep
 * until some child of any pool has written, instead of ticking again on a timer. */
static void component_pool_wait(unsigned ms)
{
  struct luna_process_pool *pools[PACKAGE_POOL_MAX+1];
  size_t n=0;
  for(int i=0; i<PACKAGE_POOL_MAX; ++i)if(g_package_pools[i].pool)pools[n++]=g_package_pools[i].pool;
  if(g_component_pool)pools[n++]=g_component_pool;
  (void)luna_process_wait(pools,n,NULL,0,(int)ms);
}
static void component_pool_install(struct dvm *vm,int is_a64)
{
  if(!vm)return;
  char executable[4096];
  if(luna_os_executable_path(executable,sizeof executable)<0)return;
  /* The Android parent is zygote, independent of the host spawn parent.
   * Reserve ranges above the application's 1000..5095 namespace. */
  g_component_pool=luna_process_pool_open(executable,is_a64 ? "--service-process-arm64" : "--service-process-arm32",811,5096);
  if(!g_component_pool) {
    fprintf(stderr,"[service-broker] unavailable: %s\n",strerror(errno));
    return;
  }
  dvm_service_set_submit(vm,component_submit,g_component_pool);
  dvm_binder_set_transport(binder_transport_send,NULL);
  dvm_binder_set_fd_transport(binder_transport_send_fds,NULL);
  dvm_binder_set_pump(component_pool_tick,component_pool_wait);
}

static bool process_exit_status(int *status)
{
  if (dvm_jni_process_exited(status)) return true;
  if (!arm_exec_guest_exit_count()) return false;
  if (status) *status=arm_exec_guest_exit_status();
  return true;
}

static void
pump_java_frame(void)
{
  component_pool_tick();
  if (luna_guest_paused() || process_exit_status(NULL) || arm_exec_guest_abort_count()) return;
  thread_dump_request_tick();
  arm_exec_main_choreographer_tick();
  static int profile=-1;
  static uint64_t sums[5],count,reported;
  if(profile<0) profile=getenv("LUNARIA_JAVA_FRAME_PROF")!=NULL;
  uint64_t marks[6]= {0};
  if(profile) marks[0]=frame_now_ns();
  struct dvm *vm = dvm_jni_vm();
  if (vm) {
    /* The main thread's Looper.  A device runs it every turn of the main
     * loop, so a Handler.postDelayed() callback lands near its due time;
     * without this it only ran when the guest itself called into Java, which
     * left armed callbacks seconds late (see dvm_main_looper_tick). */
    dvm_main_looper_tick(vm);
    if(profile) marks[1]=frame_now_ns();
    dvm_media_pump_active(vm);
    if(profile) marks[2]=frame_now_ns();
    dvm_glsurface_tick(vm);
    if(profile) marks[3]=frame_now_ns();
    /* Preferences an apply() left pending: on a device the framework writes
     * them behind the caller's back, and this is that writer. */
    dvm_prefs_flush(vm);
    if(profile) marks[4]=frame_now_ns();
    /* The input method: a game blocked on the text the player is typing
     * calls no Java of its own, so the keystrokes need a way in that does
     * not depend on the guest doing anything. */
    dvm_ime_frame(vm);
    if(profile) marks[5]=frame_now_ns();
  }
  if(profile && vm) {
    for(int i=0; i<5; ++i) sums[i]+=marks[i+1]-marks[i];
    ++count;
    if(!reported) reported=marks[5];
    if(marks[5]-reported>=10000000000ull) {
      fprintf(stderr,"[java-frame] %llu turns looper=%.3f player=%.3f glview=%.3f prefs=%.3f ime=%.3f ms/turn\n",
              (unsigned long long)count,sums[0]/1e6/count,sums[1]/1e6/count,
              sums[2]/1e6/count,sums[3]/1e6/count,sums[4]/1e6/count);
      memset(sums,0,sizeof sums);
      count=0;
      reported=marks[5];
    }
  }
}

static void
pump_run_frame(void (*run_threads)(void))
{
  static uint64_t budget_us = 0;
  static bool profile;
  if (!budget_us) {
    const char *e = getenv("LUNARIA_FRAME_US");
    long v = (e && *e) ? atol(e) : 16000;
    budget_us = v > 0 ? (uint64_t)v : 16000;
    e = getenv("LUNARIA_PUMP_PROF");
    profile = e && luna_streq(e, "1");
  }
  /* The Java half of the frame runs after the guest's share, so the share
   * is whatever the budget leaves once last frame's Java half is paid for;
   * otherwise every frame is budget + Java, and a light screen that costs
   * 9 ms to draw is held to 40 frames a second by the 16 ms before it.
   * Never less than 2 ms, so the guest still runs when the Java half alone
   * is over budget. */
  static uint64_t java_us;
  static uint64_t acc_guest, acc_java, acc_wait, acc_n;
  const uint64_t guest_us = budget_us > java_us + 2000ull ? budget_us - java_us : 2000ull;
  const uint64_t deadline = pump_now_us() + guest_us;
  for (;;) {
    const uint64_t before = arm_exec_sched_ticks();
    run_threads();
    if (process_exit_status(NULL) || arm_exec_guest_abort_count()) return;
    const uint64_t now = pump_now_us();
    if (now >= deadline)
      break;
    if (arm_exec_sched_ticks() != before)
      continue;   /* the guest is working — let it have the whole frame */
    /* Everything is parked and the Java half has a message due: the rest of
     * the guest's share would only delay it.  (A Java-only app such as a
     * Compose UI has no guest work at all, and used to idle here for most
     * of every frame while its main Looper waited.) */
    if (dvm_main_work_due(dvm_jni_vm()))
      break;
    /* Everything is parked.  Wait in small steps so that a wakeup which
     * becomes visible mid-frame is not held back until the next one. */
    (void)dvm_pump_wait_us((deadline - now > 1000ull) ? 1000u : (unsigned)(deadline - now));
  }
  const uint64_t java_start = pump_now_us();
  pump_java_frame();
  java_us = pump_now_us() - java_start;
  /* Where a pump frame's time goes.  A thread that owns GL runs only here, so the guest's share of the
   * frame is exactly what the Java half leaves; the numbers below say how much that is. */
  if (profile) {
    acc_guest += java_start - (deadline - guest_us);
    acc_java += java_us;
    if (++acc_n % 300u == 0) {
      fprintf(stderr, "[pump] per frame over %llu frames: guest %llu us, java %llu us, idle wait %llu us\n",
              (unsigned long long)acc_n, (unsigned long long)(acc_guest / acc_n),
              (unsigned long long)(acc_java / acc_n), (unsigned long long)(acc_wait / acc_n));
      acc_guest = acc_java = acc_wait = acc_n = 0;
    }
  }
  /* The window shows 60 pictures a second.  A Java half that finishes early and
   * starts the next turn at once (it has work due) runs the main Looper a
   * hundred times a second, and every turn holds the interpreter lock the
   * media player's own threads need: a video then falls behind its clock and
   * drops frames.  Leave the lock alone for the rest of the period. */
  static const uint64_t period_us = 16000;
  const uint64_t used = pump_now_us() - (deadline - guest_us);
  if (used < period_us) {
    if (profile) acc_wait += period_us - used;
    (void)dvm_pump_wait_us((unsigned)(period_us - used));
  }
}

/* Calls one no-argument (or single-null-argument) lifecycle method through the
 * ordinary JNI entry points, which route into the bytecode VM whenever the dex
 * defines the method.  Returns 0 when there is no such method. */
static int
dex_call_lifecycle(struct jvm *jvm, jobject self, const char *cls,
                   const char *method, const char *sig, int takes_null_arg)
{
  jclass k = jvm->native.FindClass(&jvm->env, cls);
  jmethodID m = k ? jvm->native.GetMethodID(&jvm->env, k, method, sig) : NULL;
  if (!m)
    return 0;
  fprintf(stderr, "[loader] dex startup: %s.%s%s\n", cls, method, sig);
  /* The platform code a device would be running this callback from. */
  char entry[64];
  snprintf(entry, sizeof entry, "activity.%s", method);
  dvm_platform_stack(entry);
  if (takes_null_arg) {
    jvalue arg = { .l = NULL }; /* a fresh launch has no savedInstanceState */
    jvm->native.CallVoidMethodA(&jvm->env, self, m, &arg);
  } else {
    jvm->native.CallVoidMethodA(&jvm->env, self, m, NULL);
  }
  dvm_platform_stack(NULL);
  return 1;
}

/* Start the package the way Android does: construct the launcher Activity and
 * run its lifecycle out of the dex.  `ANDROID_LAUNCH_ACTIVITY` comes from
 * the native APK launcher, which already parses the APK's AndroidManifest.
 *
 * This is the engine-agnostic path.  It carries no knowledge of Unity or
 * Unreal: whatever the APK's Activity does in onCreate — loading its native
 * libraries, building its player object, calling its own JNI methods — is its
 * own bytecode running.  What it does not do is drive rendering: an app that
 * draws through a GLSurfaceView is driven by callbacks from a real Android
 * framework, which lunaria does not yet deliver.  So this gets the package
 * started and pumped; frames only appear for apps whose native side presents
 * through the EGL bridge on its own thread.
 */
static int
start_manifest_providers(struct jvm *jvm, jobject context)
{
  const char *encoded = getenv("ANDROID_CONTENT_PROVIDERS");
  if (!encoded || !*encoded) {
    dvm_content_providers_startup(dvm_jni_vm(),false);
    return 0;
  }
  const char *package=getenv("ANDROID_PACKAGE_NAME");
  const char *process=getenv("ANDROID_PROCESS_NAME");
  if(!process || !*process)process=package;
  struct luna_providers providers;
  if(luna_providers_open(&providers,encoded,package)<0)return -1;
  int started=0;
  char failed[256]="";
  for(size_t index=0; index<providers.count; ++index) {
    struct luna_provider *row=&providers.items[index];
    if(!luna_provider_local(row,process))continue;
    char *entry=row->name,*authority=row->authority,*metadata=row->metadata;
    char cls[256];
    size_t n = 0;
    for (const char *p = entry; *p && n + 1 < sizeof cls; ++p)
      cls[n++] = (*p == '.') ? '/' : *p;
    cls[n] = '\0';
    snprintf(failed, sizeof failed, "%s", cls);
    if (!*cls || !dvm_jni_class_in_dex(cls)) goto provider_failed;

    jclass provider_class = jvm->native.FindClass(&jvm->env, cls);
    jmethodID ctor = provider_class ? jvm->native.GetMethodID(
                       &jvm->env, provider_class, "<init>", "()V") : NULL;
    jobject provider = (provider_class && ctor) ? jvm->native.NewObjectA(
                         &jvm->env, provider_class, ctor, NULL) : NULL;
    if (!provider) {
      fprintf(stderr, "[loader] content provider: cannot construct %s\n", cls);
      goto provider_failed;
    }
    if(jvm->native.ExceptionCheck(&jvm->env))goto provider_failed;

    jclass info_class = jvm->native.FindClass(&jvm->env,
                        "android/content/pm/ProviderInfo");
    jobject info = info_class
                   ? jvm->native.AllocObject(&jvm->env, info_class) : NULL;
    if (info && authority) {
      jfieldID field = jvm->native.GetFieldID(&jvm->env, info_class,
                                              "authority",
                                              "Ljava/lang/String;");
      jstring value = jvm->native.NewStringUTF(&jvm->env, authority);
      if (field && value)
        jvm->native.SetObjectField(&jvm->env, info, field, value);
    }
    if (info && metadata && *metadata) {
      jclass bundle_class = jvm->native.FindClass(&jvm->env,
                            "android/os/Bundle");
      jmethodID bundle_ctor = bundle_class ? jvm->native.GetMethodID(
                                &jvm->env, bundle_class, "<init>", "()V") : NULL;
      jobject bundle = (bundle_class && bundle_ctor)
                       ? jvm->native.NewObjectA(&jvm->env, bundle_class, bundle_ctor, NULL)
                       : NULL;
      if (bundle) {
        char *meta_save = NULL;
        for (char *pair = strtok_r(metadata, ",", &meta_save); pair;
             pair = strtok_r(NULL, ",", &meta_save)) {
          char *value = strchr(pair, '~');
          if (!value) continue;
          *value++ = '\0';
          char *end = NULL;
          long iv = strtol(value, &end, 0);
          if (end && *end == '\0') {
            jmethodID put = jvm->native.GetMethodID(
                              &jvm->env, bundle_class, "putInt",
                              "(Ljava/lang/String;I)V");
            if (put) {
              jvalue a[2] = {
                { .l = jvm->native.NewStringUTF(&jvm->env, pair) },
                { .i = (jint)iv }
              };
              jvm->native.CallVoidMethodA(&jvm->env, bundle, put, a);
            }
          } else {
            jmethodID put = jvm->native.GetMethodID(
                              &jvm->env, bundle_class, "putString",
                              "(Ljava/lang/String;Ljava/lang/String;)V");
            if (put) {
              jvalue a[2] = {
                { .l = jvm->native.NewStringUTF(&jvm->env, pair) },
                { .l = jvm->native.NewStringUTF(&jvm->env, value) }
              };
              jvm->native.CallVoidMethodA(&jvm->env, bundle, put, a);
            }
          }
        }
        jfieldID field = jvm->native.GetFieldID(
                           &jvm->env, info_class, "metaData", "Landroid/os/Bundle;");
        if (field)
          jvm->native.SetObjectField(&jvm->env, info, field, bundle);
      }
    }
    if (info) {
      jfieldID grant = jvm->native.GetFieldID(&jvm->env, info_class,
                                              "grantUriPermissions", "Z");
      if (grant)
        jvm->native.SetBooleanField(&jvm->env, info, grant, row->grant_uri ? JNI_TRUE : JNI_FALSE);
      jfieldID field=jvm->native.GetFieldID(&jvm->env,info_class,"processName","Ljava/lang/String;");
      if(field)jvm->native.SetObjectField(&jvm->env,info,field,
                                            jvm->native.NewStringUTF(&jvm->env,row->process));
      field=jvm->native.GetFieldID(&jvm->env,info_class,"name","Ljava/lang/String;");
      if(field)jvm->native.SetObjectField(&jvm->env,info,field,
                                            jvm->native.NewStringUTF(&jvm->env,row->name));
    }
    jmethodID attach = jvm->native.GetMethodID(
                         &jvm->env, provider_class, "attachInfo",
                         "(Landroid/content/Context;Landroid/content/pm/ProviderInfo;)V");
    if (attach) {
      jvalue args[2] = { { .l = context }, { .l = info } };
      jvm->native.CallVoidMethodA(&jvm->env, provider, attach, args);
    }
    /* ContentProvider.attachInfo calls onCreate itself; calling it again
     * here initializes each provider twice. */
    if(!attach || jvm->native.ExceptionCheck(&jvm->env))goto provider_failed;
    fprintf(stderr,"[loader] content provider: started %s (%s)\n",cls,process);
    ++started;
  }
  luna_providers_close(&providers);
  dvm_content_providers_startup(dvm_jni_vm(),false);
  return started;
provider_failed:
  fprintf(stderr, "[loader] content provider failed: %s\n", failed);
  if (jvm->native.ExceptionCheck(&jvm->env)) jvm->native.ExceptionDescribe(&jvm->env);
  luna_providers_close(&providers);
  return -1;
}

static uint32_t
arm_lookup_native_two(const char *primary, const char *fallback,
                      const char *name)
{
  uint32_t va = arm_exec_lookup_native(primary, name);
  return va ? va : arm_exec_lookup_native(fallback, name);
}

static uint32_t
arm_lookup_native_sig_two(const char *primary, const char *fallback,
                          const char *name, char *sig, size_t sig_size)
{
  uint32_t va = arm_exec_lookup_native_sig(primary, name, sig, sig_size);
  return va ? va : arm_exec_lookup_native_sig(fallback, name, sig, sig_size);
}

/* Activity.attach() gives every Activity a base Context before any native
 * code can ask it for a system service.  A bare AllocObject() Activity has
 * none, so getSystemService() failed with "unattached ContextWrapper" and the
 * engine went on to dereference the null result. */
static jobject
alloc_attached_activity(struct jvm *jvm)
{
  jobject activity = jvm->native.AllocObject(&jvm->env,
                     jvm->native.FindClass(&jvm->env, "android/app/Activity"));
  jclass context_class = jvm->native.FindClass(&jvm->env,
                         "android/content/Context");
  jobject base = context_class
                 ? jvm->native.AllocObject(&jvm->env, context_class) : NULL;
  jclass ac = jvm->native.FindClass(&jvm->env, "android/app/Activity");
  jmethodID attach = ac ? jvm->native.GetMethodID(&jvm->env, ac,
                     "attachBaseContext", "(Landroid/content/Context;)V") : NULL;
  if (activity && base && attach) {
    jvalue arg = { .l = base };
    jvm->native.CallVoidMethodA(&jvm->env, activity, attach, &arg);
  }
  return activity;
}

static int
run_dex_activity(struct jvm *jvm, int is_a64)
{
  void (*run_threads)(void) = is_a64 ? arm64_exec_run_pending_threads : arm_exec_run_pending_threads;
  const char *act = getenv("ANDROID_LAUNCH_ACTIVITY");
  if (!act || !*act) {
    fprintf(stderr, "[loader] dex startup: ANDROID_LAUNCH_ACTIVITY unset\n");
    return EXIT_FAILURE;
  }
  /* The manifest gives a dotted name; the VM and JNI want slashes. */
  char cls[256];
  size_t n = 0;
  for (const char *p = act; *p && n + 1 < sizeof cls; ++p)
    cls[n++] = (*p == '.') ? '/' : *p;
  cls[n] = '\0';

  /* The launcher class is resolved only after the Application has run: an app may define it at
   * run time from attachBaseContext (a packed or split-delivered dex), so a missing class here
   * proves nothing.  A platform component (Settings screens) resolves through FindClass below. */

  if (!(is_a64 ? arm64_exec_host_egl_init() : arm_exec_host_egl_init()))
    fprintf(stderr, "[loader] host EGL init failed\n");

  jobject base_context=NULL,application=NULL;
  if(luna_application_start(jvm,getenv("ANDROID_APPLICATION_CLASS"),
                            dvm_jni_class_in_dex,start_manifest_providers,
                            &base_context,&application)<0) {
    fprintf(stderr,"[loader] process Application initialization failed\n");
    return EXIT_FAILURE;
  }

  /* ActivityThread uses Instrumentation.newActivity(), which invokes the
   * launcher's no-argument constructor before attach()/onCreate().  Using
   * AllocObject here created an object Android can never create: every Java
   * field initializer in ComponentActivity, FragmentActivity, AppCompat and
   * the application class was skipped.  The first super.onCreate() then saw
   * null SavedStateRegistryController/FragmentController fields. */
  jclass activity_class = jvm->native.FindClass(&jvm->env, cls);
  jmethodID ctor = activity_class
                   ? jvm->native.GetMethodID(&jvm->env, activity_class, "<init>", "()V")
                   : NULL;
  jobject activity = (activity_class && ctor)
                     ? jvm->native.NewObjectA(&jvm->env, activity_class, ctor, NULL) : NULL;
  if (!activity) {
    fprintf(stderr, "[loader] dex startup: cannot construct %s\n", cls);
    return EXIT_FAILURE;
  }
  jni_set_current_activity(&jvm->env, activity);

  /* Activity.attach() establishes both ContextWrapper.mBase and the process
   * Application before any lifecycle callback.  The host framework exposes
   * those two observable pieces directly. */
  if (base_context) {
    jmethodID attach = jvm->native.GetMethodID(
                         &jvm->env, activity_class, "attachBaseContext",
                         "(Landroid/content/Context;)V");
    if (attach) {
      jvalue arg = { .l = base_context };
      jvm->native.CallVoidMethodA(&jvm->env, activity, attach, &arg);
    }
  }
  if (application) {
    jclass platform_activity = jvm->native.FindClass(&jvm->env,
                               "android/app/Activity");
    jfieldID app_field = platform_activity ? jvm->native.GetFieldID(
                           &jvm->env, platform_activity, "application",
                           "Landroid/app/Application;") : NULL;
    if (app_field)
      jvm->native.SetObjectField(&jvm->env, activity, app_field, application);
  }

  /* ActivityThread applies the manifest theme through the virtual method
   * before onCreate; AppCompat also keeps theme state in its delegate. */
  const uint32_t theme_resource = arm_exec_activity_theme(cls);
  if (theme_resource) {
    jmethodID set_theme = jvm->native.GetMethodID(
                            &jvm->env, activity_class, "setTheme", "(I)V");
    if (set_theme) {
      jvalue arg = { .i = (jint)theme_resource };
      jvm->native.CallVoidMethodA(&jvm->env, activity, set_theme, &arg);
      if (jvm->native.ExceptionCheck(&jvm->env)) return EXIT_FAILURE;
    }
  }

  dvm_jni_main_transaction(&jvm->env, true);
  dvm_jni_attach_activity(&jvm->env, activity);
  dvm_jni_activity_dispatch(&jvm->env, activity, "Created", 0);
  if (!dex_call_lifecycle(jvm, activity, cls, "onCreate",
                          "(Landroid/os/Bundle;)V", 1)) {
    fprintf(stderr, "[loader] dex startup: %s has no onCreate\n", cls);
    dvm_jni_main_transaction(&jvm->env, false);
    return EXIT_FAILURE;
  }
  dvm_jni_activity_dispatch(&jvm->env, activity, "Created", 1);
  /* The initial create/start/resume sequence is one main-thread lifecycle
   * transaction. A startActivity request made by onCreate is queued until
   * this transaction has attached its window; draining it between callbacks
   * would resume the child first and then put the launcher above it. */
  /* onStart/onResume are what make an Activity visible and running; an app
   * that starts its render thread in onResume never starts without them. */
  /* A launcher that called finish() from onCreate (a splash that starts the
   * real activity) goes straight to onDestroy, which the activity stack has
   * already delivered.  Starting, resuming or showing it again would put its
   * window back on top of the activity that replaced it, and that window
   * would take the input focus. */
  const int launcher_finished = dvm_jni_activity_finishing(&jvm->env, activity);
  if (!launcher_finished) {
    dvm_jni_activity_dispatch(&jvm->env, activity, "Started", 0);
    dex_call_lifecycle(jvm, activity, cls, "onStart",  "()V", 0);
    dvm_jni_activity_dispatch(&jvm->env, activity, "Started", 1);
  }
  if (!dvm_jni_activity_finishing(&jvm->env, activity)) {
    dex_call_lifecycle(jvm, activity, cls, "onPostCreate",
                       "(Landroid/os/Bundle;)V", 1);
  }
  if (!dvm_jni_activity_finishing(&jvm->env, activity)) {
    dvm_jni_activity_dispatch(&jvm->env, activity, "Resumed", 0);
  }
  if (!dvm_jni_activity_finishing(&jvm->env, activity)) {
    dex_call_lifecycle(jvm, activity, cls, "onResume", "()V", 0);
  }
  if (!dvm_jni_activity_finishing(&jvm->env, activity)) {
    dex_call_lifecycle(jvm, activity, cls, "onPostResume", "()V", 0);
    dvm_jni_activity_dispatch(&jvm->env, activity, "Resumed", 1);

    /* Attach the resumed Activity to its window before running its renderer.
     * SurfaceView dispatches its lifecycle callbacks through the main Looper;
     * the app's callback owns connecting its native renderer to that Surface. */
    if (!dvm_jni_activity_finishing(&jvm->env, activity))
      dvm_jni_show_activity(&jvm->env, activity);
  }
  dvm_jni_main_transaction(&jvm->env, false);
  run_threads();
  pump_java_frame();

  int max_frames = 0;
  {
    const char *mf = getenv("LUNARIA_MAX_FRAMES");
    if (mf && *mf) max_frames = atoi(mf);
  }
  fprintf(stderr, "[loader] dex startup: entering pump loop (max_frames=%d)\n",
          max_frames);
  const char *trace_frame_value = getenv("LUNARIA_TRACE_PUMP");
  const bool trace_frame = trace_frame_value && luna_streq(trace_frame_value, "1");
  dvm_media_start_event_thread(dvm_jni_vm());
  int frame = 0, exit_status = 0;
  for (; max_frames <= 0 || frame < max_frames; ++frame) {
    if (arm_exec_guest_abort_count() > 0) {
      fprintf(stderr, "[loader] guest abort — stopping dex loop (frame %d)\n", frame);
      return EXIT_FAILURE;
    }
    if (process_exit_status(&exit_status)) return exit_status;
    pump_run_frame(run_threads);
    if (process_exit_status(&exit_status)) return exit_status;
    if (arm_exec_guest_abort_count()) return EXIT_FAILURE;
    if (is_a64) arm64_exec_egl_swap();
    else arm_exec_egl_swap();
    arm_exec_glfw_poll();
    /* LUNARIA_TOUCH_FIFO / LUNARIA_TOUCH_TEST: the other pump loops replay them;
     * this one drives Unity titles whose entry point is a dex Activity. */
    touch_test_tick(frame);
    /* The framework input queue feeds Activity/View dispatch, independently
     * of the engine's Java-owned renderer. NativeActivity retains its NDK
     * input queue; Unity's Java path must not bypass its View callbacks. */
    ArmExecTouchEvent touch;
    struct dvm *input_vm=dvm_jni_vm();
    for (int n=0; input_vm && n<64 && arm_exec_touch_next(&touch); ++n)
      if(!activity_forward_touch(&touch))(void)dvm_ui_dispatch_touch(input_vm,&touch);
    int key_action,key_code,key_meta,key_repeat;
    for (int n=0; input_vm && n<16 && arm_exec_java_key_next(&key_action,&key_code,&key_meta,&key_repeat); ++n) {
      uint32_t focused=atomic_load(&activity_focused);
      if(focused && focused!=(uint32_t)getpid()) {
        unsigned char message[20]={'L','A','K','1'};
        activity_put(message+4,(uint32_t)key_action);activity_put(message+8,(uint32_t)key_code);
        activity_put(message+12,(uint32_t)key_meta);activity_put(message+16,(uint32_t)key_repeat);
        (void)activity_send_host(focused,message,sizeof message);
      } else (void)dvm_ui_dispatch_key(input_vm,key_action,key_code,key_meta,key_repeat);
    }
    stall_watch_tick();
    watchdog_tick();
    if (trace_frame && (frame < 5 || frame % 50 == 0))
      fprintf(stderr, "[loader] dex pump frame %d\n", frame);
    if (arm_exec_glfw_should_close()) {
      fprintf(stderr, "[loader] window closed — stopping dex loop (frame %d)\n", frame);
      break;
    }
  }
  if (max_frames > 0 && frame == max_frames)
    fprintf(stderr, "[loader] LUNARIA_MAX_FRAMES=%d reached — exiting dex loop\n", max_frames);
  return EXIT_SUCCESS;
}

/* Independent component VM entry: no launcher Activity or EGL/window setup. */
struct service_inbox {
  struct service_inbox *next;
  size_t size,nfds;
  int fds[LUNA_PROCESS_FD_MAX];
  unsigned char bytes[];
};
struct service_process {
  struct dvm *vm;
  struct luna_process_channel *channel;
  atomic_int fatal, io_stop;
  pthread_t io_thread;
  pthread_mutex_t inbox_lock;
  struct service_inbox *inbox_head, *inbox_tail;
  int control_fd;
  bool ui;
  unsigned published_state;
};
static bool service_process_ui(struct service_process *process)
{
  if(process->ui)return true;
  const char *dir=getenv("LUNARIA_DUMP_DIR");
  if(dir && *dir) {
    char path[4096];
    int n=snprintf(path,sizeof path,"%s/component-%d",dir,arm_exec_guest_pid());
    if(n>0 && (size_t)n<sizeof path && (!luna_file_mkdir(path,0700) || errno==EEXIST))luna_os_setenv("LUNARIA_DUMP_DIR",path,1);
  }
  if(!arm_exec_host_activity_egl_init()) { process->fatal=1;return false; }
  luna_boot_finish("component Activity");
  arm_exec_host_window_visible(0);
  process->ui=true;
  fprintf(stderr,"[activity-process] UI ready for %s\n",getenv("ANDROID_PROCESS_NAME"));
  return true;
}
static void service_process_command(void *user,const void *bytes,size_t size,const int *fds,size_t nfds)
{
  struct service_process *process=user;
  if(process->fatal)return;
  const unsigned char *command=bytes;
  if(size==12 && !memcmp(command,"LAF1",4)) {
    if((dvm_activity_state(process->vm)&4u) && !service_process_ui(process))return;
    /* Complete an already-admitted launch before acknowledging its pause. */
    dvm_main_looper_tick(process->vm);
    unsigned mode=binder_route_u32(command+8);
    if(mode==2)dvm_activity_pause(process->vm);
    else {
      dvm_activity_foreground(process->vm,mode==1);
      if(process->ui)arm_exec_host_window_visible(mode==1);
    }
    unsigned char reply[12]={'L','A','F','2'};
    memcpy(reply+4,command+4,8);
    (void)luna_process_channel_send(process->channel,reply,sizeof reply);
    return;
  }
  if(size>=36 && !memcmp(command,"LAT1",4)) {
    uint32_t count=binder_route_u32(command+24);
    if(count>LUNA_TOUCH_MAX || size!=36+12*(size_t)count)return;
    ArmExecTouchEvent touch={0};
    touch.action=(int32_t)binder_route_u32(command+4);touch.pointer_count=(int)count;
    uint64_t event=0,down=0;
    for(unsigned j=0;j<8;++j) { event|=(uint64_t)command[8+j]<<(8*j);down|=(uint64_t)command[16+j]<<(8*j); }
    touch.event_ms=(long long)event;touch.down_ms=(long long)down;
    uint32_t bits=binder_route_u32(command+28);memcpy(&touch.x,&bits,4);
    bits=binder_route_u32(command+32);memcpy(&touch.y,&bits,4);
    for(uint32_t i=0;i<count;++i) {
      touch.pointers[i].id=(int32_t)binder_route_u32(command+36+12*i);
      bits=binder_route_u32(command+40+12*i);memcpy(&touch.pointers[i].x,&bits,4);
      bits=binder_route_u32(command+44+12*i);memcpy(&touch.pointers[i].y,&bits,4);
    }
    (void)dvm_ui_dispatch_touch(process->vm,&touch);
    return;
  }
  if(size==20 && !memcmp(command,"LAK1",4)) {
    (void)dvm_ui_dispatch_key(process->vm,(int32_t)binder_route_u32(command+4),(int32_t)binder_route_u32(command+8),
        (int32_t)binder_route_u32(command+12),(int32_t)binder_route_u32(command+16));
    return;
  }
  if(dvm_binder_receive_fds(process->vm,NULL,bytes,size,fds,nfds))return;
  int status=dvm_service_dispatch(process->vm,bytes,size);
  unsigned char reply[8]= {'L','S','R','1',0,0,0,0};
  for(unsigned i=0; i<4; ++i)reply[4+i]=(unsigned char)((uint32_t)status>>(i*8));
  int rc=luna_process_channel_send(process->channel,reply,sizeof reply);
  if(rc<0 || status==-EIO)process->fatal=1;
  fprintf(stderr,"[service-process] command result=%d\n",status);
}
/* Binder's transport must not depend on the application's main Looper. A
 * service onBind/onCreate may hold a Java monitor while Binder threads keep
 * serving transactions. Only component lifecycle and connection callbacks
 * belong to the main thread. The socket blocks in poll when there is no work. */
static void service_process_receive(void *user, const void *bytes, size_t size)
{
  struct service_process *process = user;
  if (dvm_binder_receive_io(process->vm, bytes, size)) return;
  struct service_inbox *message = malloc(sizeof *message + size);
  if (!message) {
    atomic_store(&process->fatal, 1);
    return;
  }
  message->nfds=0;
  size_t nfds=0;
  const int *fds=luna_process_message_fds(&nfds);
  for(size_t i=0; i<nfds; ++i) {
    int fd=luna_fd_dup(fds[i],0,1);
    if(fd<0) {
      for(size_t j=0; j<message->nfds; ++j)luna_fd_close(message->fds[j]);
      free(message);
      atomic_store(&process->fatal,1);
      return;
    }
    message->fds[message->nfds++]=fd;
  }
  message->next = NULL;
  message->size = size;
  memcpy(message->bytes, bytes, size);
  pthread_mutex_lock(&process->inbox_lock);
  if (process->inbox_tail) process->inbox_tail->next = message;
  else process->inbox_head = message;
  process->inbox_tail = message;
  pthread_mutex_unlock(&process->inbox_lock);
}
static void *service_process_io(void *user)
{
  struct service_process *process = user;
  while (!atomic_load(&process->io_stop)) {
#ifdef _WIN32
    /* The inherited native pipe is never put in the guest descriptor table. */
    int rc = luna_process_channel_tick(process->channel, service_process_receive, process);
    if (!rc) usleep(10000);
#else
    struct pollfd fd = luna_pollfd_make(process->control_fd, POLLIN);
    int rc = luna_socket_poll(&fd, 1, 100);
    if (rc < 0 && errno == EINTR) continue;
    if (rc > 0) rc = luna_process_channel_tick(process->channel, service_process_receive, process);
#endif
    if (rc < 0) {
      atomic_store(&process->fatal, 1);
      break;
    }
  }
  return NULL;
}
static void service_process_drain(struct service_process *process)
{
  for (unsigned n = 0; n < 32; ++n) {
    pthread_mutex_lock(&process->inbox_lock);
    struct service_inbox *message = process->inbox_head;
    if (message) {
      process->inbox_head = message->next;
      if (!process->inbox_head) process->inbox_tail = NULL;
    }
    pthread_mutex_unlock(&process->inbox_lock);
    if (!message) break;
    service_process_command(process, message->bytes, message->size,message->fds,message->nfds);
    for(size_t i=0; i<message->nfds; ++i)luna_fd_close(message->fds[i]);
    free(message);
  }
}
static int run_service_process(struct jvm *jvm,int is_a64,int control_fd)
{
  struct service_process process= {0};
  process.channel=luna_process_channel_open(control_fd);
  if(!process.channel) {
    fprintf(stderr,"[service-process] control channel: %s\n",strerror(errno));
    return EXIT_FAILURE;
  }
  process.vm=dvm_jni_vm();
  process.control_fd=control_fd;
  atomic_init(&process.fatal,0);
  atomic_init(&process.io_stop,0);
  process.published_state=0;
  int io_error=pthread_mutex_init(&process.inbox_lock,NULL);
  if(io_error) {
    luna_process_channel_close(process.channel);
    return EXIT_FAILURE;
  }
  dvm_content_providers_startup(process.vm,true);
  g_service_channel=process.channel;
  dvm_binder_set_transport(binder_transport_send,NULL);
  dvm_binder_set_fd_transport(binder_transport_send_fds,NULL);
  dvm_binder_set_pump(NULL,NULL);
  io_error=pthread_create(&process.io_thread,NULL,service_process_io,&process);
  if(io_error) {
    g_service_channel=NULL;
    pthread_mutex_destroy(&process.inbox_lock);
    luna_process_channel_close(process.channel);
    return EXIT_FAILURE;
  }
  jobject base=NULL,application=NULL;
  int result=EXIT_FAILURE;
  if(!process.vm || luna_application_start(jvm,getenv("ANDROID_APPLICATION_CLASS"),
      dvm_jni_class_in_dex,start_manifest_providers,&base,&application)<0) {
    fprintf(stderr,"[service-process] Application initialization failed\n");
    goto done;
  }
  fprintf(stderr,"[service-process] ready: %s pid=%d\n",
          getenv("ANDROID_PROCESS_NAME") ? getenv("ANDROID_PROCESS_NAME") : "?",arm_exec_guest_pid());
  /* Application.onCreate may already have started Java workers. Receiver
   * allocation and handler enqueue both mutate the shared VM heap. */
  dvm_gil_acquire(process.vm);
  dvm_deliver_boot_completed(process.vm);
  dvm_gil_release(process.vm);
  void (*run_threads)(void)=is_a64 ? arm64_exec_run_pending_threads : arm_exec_run_pending_threads;
  result=EXIT_SUCCESS;
  while(!process.fatal) {
    int status=0;
    if(process_exit_status(&status)) {
      result=status;
      break;
    }
    service_process_drain(&process);
    unsigned state=dvm_activity_state(process.vm);
    if((state&4u) && !service_process_ui(&process))break;
    if(process.ui && (state&6u)) {
      pump_run_frame(run_threads);
      if(is_a64)arm64_exec_egl_swap();else arm_exec_egl_swap();
      arm_exec_glfw_poll();
      ArmExecTouchEvent touch;
      for(int n=0;n<64 && arm_exec_touch_next(&touch);++n)(void)dvm_ui_dispatch_touch(process.vm,&touch);
      int action,key,meta,repeat;
      for(int n=0;n<16 && arm_exec_java_key_next(&action,&key,&meta,&repeat);++n)
        (void)dvm_ui_dispatch_key(process.vm,action,key,meta,repeat);
      if(arm_exec_glfw_should_close()) {
        if(!arm_exec_host_window_close_requested())break;
        arm_exec_host_window_visible(1);
        dvm_activity_back(process.vm);
      }
    } else {
      run_threads();
      dvm_main_looper_tick(process.vm);
      dvm_prefs_flush(process.vm);
      usleep(1000);
    }
    state=dvm_activity_state(process.vm);
    if(state!=process.published_state) {
      unsigned char message[8]={'L','A','V','1'};
      activity_put(message+4,state);
      (void)luna_process_channel_send(process.channel,message,sizeof message);
      process.published_state=state;
      if(process.ui)arm_exec_host_window_visible((state&1u) && !(state&8u));
    }
  }
  if(process.fatal)result=EXIT_FAILURE;
done:
  if(process.ui) {
    unsigned char closed[8]={'L','A','V','1'};
    (void)luna_process_channel_send(process.channel,closed,sizeof closed);
  }
  dvm_content_providers_startup(process.vm,false);
  atomic_store(&process.io_stop,1);
  pthread_join(process.io_thread,NULL);
  while(process.inbox_head) {
    struct service_inbox *next=process.inbox_head->next;
    for(size_t i=0; i<process.inbox_head->nfds; ++i)luna_fd_close(process.inbox_head->fds[i]);
    free(process.inbox_head);
    process.inbox_head=next;
  }
  pthread_mutex_destroy(&process.inbox_lock);
  g_service_channel=NULL;
  luna_process_channel_close(process.channel);
  return result;
}

static int
run_jni_game_arm64(struct jvm *jvm)
{
  /* Neither engine's native entry point is exported.  An ordinary Android
   * app has none: its entry point is the launcher Activity, in the dex.  With
   * a bytecode VM that is runnable, so start it the way Android does instead
   * of giving up on the package. */
  int result = run_dex_activity(jvm, 1);
  int exit_status=0;
  if (process_exit_status(&exit_status)) return exit_status;
  if (result == EXIT_SUCCESS) return EXIT_SUCCESS;
  fprintf(stderr, "[loader] arm64: no known entry point\n");
  return EXIT_FAILURE;
}

static int
run_jni_game_arm(struct jvm *jvm)
{
  const char *launcher = getenv("ANDROID_LAUNCH_ACTIVITY");
  if (launcher && *launcher) {
    int result = run_dex_activity(jvm, 0), status = 0;
    return process_exit_status(&status) ? status : result;
  }

  /* Unity <= 2019: all methods on UnityPlayer.
   * Unity 2020+:  render/lifecycle moved to UnityPlayerForActivityOrService. */
  static const char *cls      = "com.unity3d.player.UnityPlayer";
  static const char *cls_svc  = "com.unity3d.player.UnityPlayerForActivityOrService";

  /* Helper: look up from primary class, fall back to the service class */
#define LOOKUP2(name) arm_lookup_native_two(cls, cls_svc, name)
#define LOOKUP2_SIG(name, sig_buf) \
   arm_lookup_native_sig_two(cls, cls_svc, name, sig_buf, sizeof(sig_buf))

  uint32_t va_init_jni = arm_exec_lookup_native(cls, "initJni");
  uint32_t va_done     = LOOKUP2("nativeDone");
  uint32_t va_render   = LOOKUP2("nativeRender");
  uint32_t va_resume   = LOOKUP2("nativeResume");
  uint32_t va_focus    = LOOKUP2("nativeFocusChanged");
  char recreate_sig[128] = {0};
  uint32_t va_recreate = LOOKUP2_SIG("nativeRecreateGfxState", recreate_sig);
  uint32_t va_inject   = arm_exec_lookup_native(cls, "nativeInjectEvent");
  uint32_t va_file     = arm_exec_lookup_native(cls, "nativeFile");
  uint32_t va_resize   = LOOKUP2("nativeResize");
  uint32_t va_fwd_dalv = LOOKUP2("nativeForwardEventsToDalvik");
  uint32_t fwd_flag_va = 0; /* Unity 5.3 ForwardEventsToDalvik BSS byte */

#undef LOOKUP2
#undef LOOKUP2_SIG

  if (!va_init_jni || !va_render) {
    warnx("not a unity jni lib");
    return EXIT_FAILURE;
  }

  uint32_t env = arm_exec_env_va();
  const jobject context = alloc_attached_activity(jvm);
  uint32_t ctx = (uint32_t)(uintptr_t)context;
  jni_set_current_activity(&jvm->env, context);
  uint32_t mono_root = mono_export_call("mono_get_root_domain");

  /* JIT trampolines must exist before initJni — Unity 4.x maps mscorlib inside
   * initJni, and mono branches into uninitialized codeman slots without mini_init. */
  arm_exec_ensure_mono_trampolines();
  dump_mono_defaults("after mono trampolines");

  /* Mount the APK before initJni.  On a real device UnityPlayer passes
   * getPackageCodePath() (the .apk file) via nativeFile during construction,
   * before initJni reads assets/bin/Data.  Calling nativeFile after initJni
   * leaves ArchiveFileSystem unmounted and splash upload runs with unset
   * texture callbacks. */
  if (va_file) {
    const char *apk = lunaria_apk_mount_path();
    if (apk && *apk) {
      fprintf(stderr, "[loader] calling nativeFile (%s)...\n", apk);
      jobject str = jvm->native.NewStringUTF(&jvm->env, apk);
      arm_exec_call(va_file, env, ctx, (uint32_t)(uintptr_t)str, 0);
      arm_exec_run_pending_threads();
    }
  }

  fprintf(stderr, "[loader] calling initJni (va=0x%08x) mono_root_domain=0x%08x...\n",
          va_init_jni, mono_root);

  arm_exec_call(va_init_jni, env, ctx, ctx, 0);
  arm_exec_run_pending_threads();
  fprintf(stderr, "[loader] initJni done: mono_root_domain=0x%08x\n",
          mono_export_call("mono_get_root_domain"));
  dump_mono_defaults("after initJni");

  /* Unity registers paths in initJni; register embedded machine.config before
   * nativeRender calls mono_jit_init_version (gmisc-unix.c:69 otherwise). */
  arm_exec_prepare_mono_config();
  arm_exec_sync_mono_domain_slot();

  /* mono_file_map_open/… are hooked via SVC; leave Unity's override from initJni
   * unless it blocks our hooks (cleared on libunity load if needed). */

  /* EGL は main() の arm_exec_jni_onload より前に初期化済み。
   * 念のため再度 make-current を試みる（arm_exec_host_egl_init は冪等）。 */
  if (!arm_exec_host_egl_init())
    fprintf(stderr, "[loader] host EGL re-init failed — GL calls may be no-ops\n");

  /* initJni/threads may overflow the ARM stack if Mono recurses deeply.
   * Reset saved R4-R11 so nativeRecreateGfxState starts with a clean register state. */
  arm_exec_reset_saved_regs();

  if (va_recreate) {
    const jobject fake_surf = jvm->native.AllocObject(&jvm->env,
                              jvm->native.FindClass(&jvm->env, "android/view/Surface"));
    /* Unity 4.x: nativeRecreateGfxState(Landroid/view/Surface;)V  — Surface only
     * Unity 5+ : nativeRecreateGfxState(ILandroid/view/Surface;)V — displayId + Surface
     * Java 側は updateGLDisplay(0, surface) で主ディスプレイ=0 を渡す。
     * 1 を渡すと Surface が G[1] に格納され、メインスレッドが待つ G[0]
     * (libunity 0x02e601a0 相当) が永遠に 0 のまま cond_wait でデッドロック
     * する (Unity 2023 IL2CPP で確認)。 */
    int unity4_sig = (recreate_sig[0] == '(' && recreate_sig[1] == 'L');
    if (unity4_sig) {
      fprintf(stderr, "[loader] calling nativeRecreateGfxState (Unity4 surface-only)...\n");
      arm_exec_call(va_recreate, env, ctx, (uint32_t)(uintptr_t)fake_surf, 0);
    } else {
      fprintf(stderr, "[loader] calling nativeRecreateGfxState (displayId=0)...\n");
      arm_exec_call(va_recreate, env, ctx, 0, (uint32_t)(uintptr_t)fake_surf);
    }
    arm_exec_run_pending_threads();
    fprintf(stderr, "[loader] nativeRecreateGfxState done\n");
  }
  dump_mono_defaults("after nativeRecreateGfxState");
  /* ウィンドウサイズを通知。nativeResize は (IIII)V = (w, h, texW, texH):
   * libunity は touch スケールを xscale=w/texW, yscale=h/texH で計算する
   * (libunity+0x39c7d0)。texW/texH は AAPCS でスタック渡しのため
   * arm_exec_call (レジスタ 4 本のみ) だと 0 を読み scale=inf になり、
   * 以後の全タッチ座標が inf に化ける (GUI.Button が反応しない真因)。 */
  fprintf(stderr, "[loader] calling nativeResize...\n");
  if (va_resize) {
    int w = arm_exec_fb_width(), h = arm_exec_fb_height();
    arm_exec_call6(va_resize, env, ctx, (uint32_t)w, (uint32_t)h,
                   (uint32_t)w, (uint32_t)h);
  }
  fprintf(stderr, "[loader] calling nativeFocusChanged...\n");
  if (va_focus)
    arm_exec_call(va_focus, env, ctx, 1, 0);
  /* APK meta-data unityplayer.ForwardNativeEventsToDalvik=true makes
   * Unity 5.x nativeInjectEvent skip the native queue (return 0) when the
   * forward-to-Dalvik flag byte is set.  We have no Dalvik touch dispatch —
   * inject is our only path — so force the flag clear.  The JNI call itself
   * can no-op if Unity's Scoped* TLS (+0x104) is busy; poke the BSS byte
   * when the Unity 5.3 strb pattern matches. */
  if (va_fwd_dalv) {
    fprintf(stderr, "[loader] nativeForwardEventsToDalvik(false)\n");
    arm_exec_call(va_fwd_dalv, env, ctx, 0, 0);
    /* Unity 5.3.3: strb r7,[r0,#0xc] at fwd+0x118; literals at +0x154/+0x158 */
    if (arm_exec_read32(va_fwd_dalv + 0x118u) == 0xe5c0700cu) {
      uint32_t lit0 = arm_exec_read32(va_fwd_dalv + 0x154u);
      uint32_t lit1 = arm_exec_read32(va_fwd_dalv + 0x158u);
      fwd_flag_va = (va_fwd_dalv + 0x118u) + lit0 + lit1 + 0xcu;
      uint32_t word = arm_exec_read32(fwd_flag_va & ~3u);
      unsigned sh = (fwd_flag_va & 3u) * 8u;
      unsigned cur = (word >> sh) & 0xffu;
      if (cur) {
        arm_exec_write32(fwd_flag_va & ~3u, word & ~(0xffu << sh));
        fprintf(stderr, "[loader] cleared ForwardEventsToDalvik flag "
                        "@ 0x%08x (was %u)\n", fwd_flag_va, cur);
      } else {
        fprintf(stderr, "[loader] ForwardEventsToDalvik flag @ 0x%08x "
                        "already 0\n", fwd_flag_va);
      }
    }
  }
  fprintf(stderr, "[loader] calling nativeResume...\n");
  if (va_resume)
    arm_exec_call(va_resume, env, ctx, 0, 0);
  fprintf(stderr, "[loader] nativeResume done, running pending threads...\n");
  arm_exec_run_pending_threads();
  fprintf(stderr, "[loader] entering render loop\n");
  schedule_unsafe_alarm_dump();

  /* 注意: nativeDone() はここでは呼ばない。Unity 5+ では nativeDone() は
   * UnityPlayer.destroy() からの終了処理であり、レンダーループ前に呼ぶと
   * エンジンが quit 状態になり nativeRender が即 return する。 */

  /* limp mode: nativeRender が失敗(0)を返してもループを続ける。
   * スタブ未実装による一過性の失敗後も他のサブシステムは前進し得る。 */
  int frame_count = 0, fail_streak = 0, last_ok = -1, resized_after_init = 0;
  int max_frames = 0;
  {
    const char *mf = getenv("LUNARIA_MAX_FRAMES");
    if (mf && *mf) max_frames = atoi(mf);
  }
  for (;;) {
    if (max_frames > 0 && frame_count >= max_frames) {
      fprintf(stderr, "[loader] LUNARIA_MAX_FRAMES=%d reached — exiting render loop\n",
              max_frames);
      break;
    }
    /* フォーカス再送: 実機では surfaceChanged 後に focus が届く。
     * ループ前の nativeFocusChanged はエンジン初期化で上書きされる
     * 疑いがあるため、タップ前に再送して入力ゲートを開く */
    {
      static int tt_frame = 60, tt_parsed = 0;
      if (!tt_parsed) {
        tt_parsed = 1;
        const char *tf = getenv("LUNARIA_TOUCH_FRAME");
        if (tf) {
          int v = atoi(tf);
          if (v > 0) tt_frame = v;
        }
      }
      if (getenv("LUNARIA_TOUCH_TEST") && frame_count == tt_frame - 10 &&
          tt_frame > 10 && va_focus) {
        arm_exec_call(va_focus, env, ctx, 1, 0);
        fprintf(stderr, "[loader] nativeFocusChanged(1) re-sent (frame %d)\n",
                frame_count);
      }
    }
    touch_test_tick(frame_count);
    /* GLFW mouse -> one MotionEvent per queued sample.  Each object carries
     * its own immutable payload (JVM_OBJECT_MOTION); Unity keeps the jobject
     * and reads it again during PlayerLoop.  One inject per frame. */
    ArmExecTouchEvent te;
    if (va_inject && arm_exec_touch_next(&te)) {
      /* Re-clear in case Java/meta-data path set the flag during startup. */
      if (fwd_flag_va) {
        uint32_t word = arm_exec_read32(fwd_flag_va & ~3u);
        unsigned sh = (fwd_flag_va & 3u) * 8u;
        if ((word >> sh) & 0xffu)
          arm_exec_write32(fwd_flag_va & ~3u, word & ~(0xffu << sh));
      }
      if (va_fwd_dalv)
        arm_exec_call(va_fwd_dalv, env, ctx, 0, 0);
      lunaria_touch_event lev = touch_to_lunaria(&te);
      jobject motion_ev = jvm_new_motion_event(jvm, &lev);
      int handled = arm_exec_call(va_inject, env, ctx,
                                  (uint32_t)(uintptr_t)motion_ev, 0);
      static int inj_log = 0;
      if (inj_log < 100) {
        fprintf(stderr, "[loader] injectEvent action=%d x=%.0f y=%.0f -> %d\n",
                te.action, te.x, te.y, handled);
        ++inj_log;
      }
    }
    /* UnityPlayer GL thread loop: executeGLThreadJobs() then nativeRender().
     * nativeRender MUST run to completion: abandoning it mid-PlayerLoop leaves
     * Unity's reentrancy guard set, making every subsequent frame bail with
     * "PlayerLoop called recursively!".  Use the unlimited variant. */
    arm_exec_drain_gl_thread_jobs();
    int ok = arm_exec_call_unlimited(va_render, env, ctx, 0, 0);
    /* A guest process termination ends its GL thread as well.  Preserve
     * guest memory: nativeRender's return value does not identify a fault
     * and cannot authorize resetting engine state at a fixed address. */
    if (arm_exec_guest_exit_count() > 0 || arm_exec_guest_abort_count() > 0) {
      fprintf(stderr, "[loader] guest process terminated during nativeRender "
                      "(frame %d)\n", frame_count);
      break;
    }
    /* Android では surfaceChanged -> nativeResize がエンジン初期化後にも
     * 届く。ループ前の nativeResize はエンジン未初期化で無視されるため
     * (画面が 128x128 の既定値のままになる)、初回フレーム完了後に再送する。 */
    int resized_w = 0, resized_h = 0;
    if (arm_exec_take_view_resize(&resized_w, &resized_h) && va_resize) {
      arm_exec_call6(va_resize, env, ctx, (uint32_t)resized_w, (uint32_t)resized_h,
                     (uint32_t)resized_w, (uint32_t)resized_h);
      fprintf(stderr, "[loader] nativeResize(%d,%d) — view resized\n",
              resized_w, resized_h);
    }
    if (!resized_after_init && frame_count >= 1 && va_resize) {
      int w = arm_exec_fb_width(), h = arm_exec_fb_height();
      arm_exec_call6(va_resize, env, ctx, (uint32_t)w, (uint32_t)h,
                     (uint32_t)w, (uint32_t)h);
      resized_after_init = 1;
      fprintf(stderr, "[loader] nativeResize(%d,%d,%d,%d) re-sent after first frame\n",
              w, h, w, h);
    }
    /* LUNARIA_TOUCH_DIAG=cntSyncVA,cntPhaseVA,getTouchVA:
     * 毎フレーム libunity のタッチカウント関数をゲスト呼び出しして
     * 「C# スクリプトが見る値」を直接観測する (診断用)。 */
    {
      static uint32_t dg_cnt_sync, dg_cnt_phase, dg_get;
      static int dg_parsed;
      if (!dg_parsed) {
        dg_parsed = 1;
        const char *d = getenv("LUNARIA_TOUCH_DIAG");
        if (d) sscanf(d, "%x,%x,%x", &dg_cnt_sync, &dg_cnt_phase, &dg_get);
      }
      if (dg_cnt_sync) {
        int cs = arm_exec_call(dg_cnt_sync, 0, 0, 0, 0);
        int cp = dg_cnt_phase ? arm_exec_call(dg_cnt_phase, 0, 0, 0, 0) : -1;
        static int last_cs = -1, last_cp = -1;
        if (cs != last_cs || cp != last_cp) {
          fprintf(stderr, "[diag] frame=%d touchCount sync=%d phase=%d\n",
                  frame_count, cs, cp);
          last_cs = cs;
          last_cp = cp;
        }
        if (cs > 0 && dg_get) {
          const uint32_t out = 0x41013800; /* STR_SCRATCH 後半 */
          int ok2 = arm_exec_call(dg_get, 0, out, 0, 0);
          fprintf(stderr, "[diag]   GetTouch(0)=%d id=%d x=%f y=%f "
                          "phase=%u f34=%u f38=%u f3c=%u tap=%u\n", ok2,
                  (int)arm_exec_read32(out),
          (double)*(float *)&(uint32_t) {
            arm_exec_read32(out + 4)
          },
          (double)*(float *)&(uint32_t) {
            arm_exec_read32(out + 8)
          },
          arm_exec_read32(out + 0x24), arm_exec_read32(out + 0x34),
          arm_exec_read32(out + 0x38), arm_exec_read32(out + 0x3c),
          arm_exec_read32(out + 0x20));
        }
      }
    }
    /* UnityMain などのゲストスレッドにも実行時間を与える */
    arm_exec_run_pending_threads();
    pump_java_frame();
    /* Unity はeglSwapBuffersをJava側に任せる場合があるのでここで呼ぶ */
    arm_exec_egl_swap();
    ++frame_count;
    if (ok != last_ok || (frame_count <= 5) || (frame_count % 100 == 0)) {
      fprintf(stderr, "[loader] nativeRender -> %d (frame %d)\n", ok, frame_count);
      last_ok = ok;
    }
    if (getenv("LUNARIA_TRACE_HEAP"))
      fprintf(stderr, "[loader] heap used = %u MB (frame %d)\n",
              arm_exec_heap_used() >> 20, frame_count);
    if (getenv("LUNARIA_TRACE_MONO") &&
        (frame_count == 1 || frame_count == 10 || frame_count == 100))
      dump_mono_defaults("render loop");
    fail_streak = ok ? 0 : fail_streak + 1;
    /* 失敗が続いたらフレームペーシングして CPU/スワップ暴走を防ぐ */
    if (fail_streak > 3)
      usleep(16000);
    if (arm_exec_glfw_should_close()) break;
  }

  /* 終了処理: nativeDone() は UnityPlayer.destroy() 相当 */
  if (va_done)
    arm_exec_call(va_done, env, ctx, 0, 0);

  return EXIT_SUCCESS;
}

/* GCC's optimize attribute has no clang counterpart; optnone is the equivalent. */
#if defined(__clang__)
#define LUNARIA_NOOPT __attribute__((optnone))
#else
#define LUNARIA_NOOPT __attribute__((optimize(0)))
#endif
LUNARIA_NOOPT static void
raw_start(void *entry, int argc, const char *argv[])
{
  // XXX: make this part of the linker when it's rewritten
#if ANDROID_X86_LINKER && defined(__i386__)
  __asm__("mov 2*4(%ebp),%eax"); /* entry */
  __asm__("mov 3*4(%ebp),%ecx"); /* argc */
  __asm__("mov 4*4(%ebp),%edx"); /* argv */
  __asm__("mov %edx,%esp"); /* trim stack. */
  __asm__("push %edx"); /* push argv */
  __asm__("push %ecx"); /* push argc */
  __asm__("sub %edx,%edx"); /* no rtld_fini function */
  __asm__("jmp *%eax"); /* goto entry */
#else
  warnx("raw_start not implemented for this asm platform, can't execute binaries.");
#endif
}

void luna_archive_show_failure(void);
int luna_apk_prepare(int *argc, const char ***argv);

#ifndef _WIN32
#ifdef __linux__
/* A tracer can itself be terminated with the foreground process group.
 * Use only async-signal-safe calls and preserve normal SIGTERM termination. */
static void host_term_report(int sig, siginfo_t *info, void *context)
{
  (void)context;
  char path[48] = "/proc/", line[96] = "[host-term] sender=";
  size_t n = sizeof "[host-term] sender=" - 1;
  unsigned pid = (unsigned)info->si_pid;
  char digits[16];
  size_t used = 0;
  do {
    digits[used++] = (char)('0' + pid % 10);
    pid /= 10;
  } while (pid);
  size_t pos = sizeof "/proc/" - 1;
  while (used) path[pos++] = line[n++] = digits[--used];
  memcpy(path + pos, "/comm", sizeof "/comm");
  int fd = open(path, O_RDONLY | O_CLOEXEC);
  if (fd >= 0) {
    line[n++] = ' ';
    ssize_t len = read(fd, line + n, sizeof line - n - 1);
    close(fd);
    if (len > 0) n += (size_t)len;
  }
  if (line[n - 1] != '\n') line[n++] = '\n';
  ssize_t written = write(STDERR_FILENO, line, n);
  (void)written;
  raise(sig);
}
#endif

/* A heap check that fails inside libc ("realloc(): invalid next size") aborts with
 * one line of text and nothing about who was running.  The thread that detects the
 * corruption is rarely the one that caused it, but its stack still names the
 * allocation that tripped, which is the first thing needed to find the writer. */
static void
host_abort_report(int sig)
{
  void *frames[48];
  int n = luna_os_backtrace(frames, 48);
  fprintf(stderr, "\n[host-abort] signal %d on a host thread; stack:\n", sig);
  luna_os_backtrace_print(frames, n);
  signal(sig, SIG_DFL);
  raise(sig);
}
#endif

static int run_android_vm(int is_a64, int control_fd)
{
  const bool service_process = control_fd >= 0;
  const char *libdir = getenv("ANDROID_NATIVE_LIB_DIR");
  if (!libdir || !*libdir) {
    fprintf(stderr, "[loader] missing ANDROID_NATIVE_LIB_DIR\n");
    if (service_process) close(control_fd);
    return EXIT_FAILURE;
  }

  static struct jvm jvm;
  jvm_init(&jvm);
  int init_ok = is_a64 ? arm64_exec_context_init(&jvm)
                : arm_exec_context_init(&jvm);
  if (init_ok < 0) {
    fprintf(stderr, "[loader] %s context init failed\n", is_a64 ? "arm64" : "arm32");
    if (service_process) close(control_fd);
    return EXIT_FAILURE;
  }
  const char *data_root=getenv("LUNARIA_DATA_ROOT");
  const char *gms_profile=getenv("LUNARIA_GMS_PROFILE");
  char state_root[4096],state_dir[4096];
  if (data_root && luna_google_accounts_directory(data_root,
      gms_profile && *gms_profile ? gms_profile : "default",
      state_root,sizeof state_root)==0 &&
      snprintf(state_dir,sizeof state_dir,"%s/processes",state_root)<(int)sizeof state_dir) {
    int state_error=luna_process_state_open(state_dir);
    if (state_error) fprintf(stderr,"[loader] process registry: %s\n",strerror(-state_error));
  }
  arm_exec_set_main_lib_dir(libdir);
  if (!service_process && !arm_exec_host_egl_init())
    fprintf(stderr, "[loader] early APK-process host EGL init failed\n");
  /* Same platform images a device maps before zygote forks the app. */
  if (is_a64)
    a64_preload_platform_libs();

  if(!service_process)component_pool_install(dvm_jni_vm(),is_a64);
  int ret = service_process ? run_service_process(&jvm,is_a64,control_fd) : run_dex_activity(&jvm, is_a64);
  if(g_component_pool)dvm_service_set_submit(dvm_jni_vm(),NULL,NULL);
  (void)process_exit_status(&ret);
  luna_comp_stop();
  arm_exec_begin_shutdown();
  dvm_jni_shutdown();
  /* Close and reap every owned process before the host display goes away.
   * Stopping the VM first prevents workers from entering a closing pool. */
  for(int i=0;i<PACKAGE_POOL_MAX;++i) {
    if(g_package_pools[i].pool)luna_process_pool_close(g_package_pools[i].pool);
    free(g_package_pools[i].package);free(g_package_pools[i].services);free(g_package_pools[i].providers);
    memset(&g_package_pools[i],0,sizeof g_package_pools[i]);
  }
  if(g_component_pool) {luna_process_pool_close(g_component_pool);g_component_pool=NULL;}
  arm_exec_shutdown_engines();
  jvm_release(&jvm);
  printf("exiting\n");
  return ret;
}

#ifdef LUNARIA_COMPONENT
int luna_component_main(int fd, uint32_t endpoint, char **env, const char *apk, const char *profile,
                        void *module)
{
  extern void *luna_component_image;
  luna_component_image = module;
  /* Copy the launch snapshot into the VM-local environment. */
  for (size_t i = 0; env[i]; ++i) {
    char *sep = strchr(env[i], '=');
    if (!sep) continue;
    *sep = 0;
    int rc = setenv(env[i], sep + 1, 1);
    *sep = '=';
    if (rc) goto fail;
  }
  char id[32];
  snprintf(id, sizeof id, "%u", endpoint);
  if (setenv("LUNARIA_BINDER_ENDPOINT", id, 1)) goto fail;
  const char *args[] = {"lunaria", "--service-host", "--profile", profile, apk, NULL};
  const char **argv = args;
  int argc = 5;
  if (luna_apk_prepare(&argc, &argv) || argc != 3 ||
      (strcmp(argv[1], "--service-process-arm64") && strcmp(argv[1], "--service-process-arm32"))) goto fail;
  fprintf(stderr, "[component] %s host=%ld endpoint=%u\n", getenv("ANDROID_PROCESS_NAME"),
          (long)getpid(), endpoint);
  const char *engine = getenv("LUNARIA_THREADS_RUN_ENGINE");
  arm64_exec_threads_run_engine(!(engine && engine[0] == '0'));
  return run_android_vm(!strcmp(argv[1], "--service-process-arm64"), fd);
fail:
  close(fd);
  return EXIT_FAILURE;
}
#endif

#ifdef _WIN32
static int
lunaria_main(int argc, const char *argv[])
#else
int
main(int argc, const char *argv[])
#endif
{
  /* Keep loader milestones in chronological order when stdout and stderr are
   * redirected to one startup log.  Fully buffered stdout otherwise leaves
   * "loading module" and dependency messages at the end of the file. */
  setvbuf(stdout, NULL, _IOLBF, 0);
  luna_os_tune_allocator();
  {
    /* The first process names itself, so that the component processes it starts can tell they are not it. */
    char main_pid[32];
    snprintf(main_pid, sizeof main_pid, "%d", (int)getpid());
    luna_os_setenv("LUNARIA_MAIN_PID", main_pid, 0);
    /* The component processes do not read the touch FIFO (they would take the taps), but they do
     * watch this file for "shot -ui". */
    const char *fifo = getenv("LUNARIA_TOUCH_FIFO");
    char trigger[600];
    if (fifo && *fifo && snprintf(trigger, sizeof trigger, "%s.ui-shot", fifo) < (int)sizeof trigger)
      luna_os_setenv("LUNARIA_UI_SHOT_TRIGGER", trigger, 0);
    if (fifo && *fifo && snprintf(trigger, sizeof trigger, "%s.ui-tap", fifo) < (int)sizeof trigger)
      luna_os_setenv("LUNARIA_UI_TAP_TRIGGER", trigger, 0);
  }
#ifndef _WIN32
#ifdef __linux__
  if (getenv("LUNARIA_TRACE_SIGTERM") && !strcmp(getenv("LUNARIA_TRACE_SIGTERM"), "1")) {
    struct sigaction action = {0};
    action.sa_sigaction = host_term_report;
    action.sa_flags = SA_SIGINFO | SA_RESETHAND;
    sigemptyset(&action.sa_mask);
    if (sigaction(SIGTERM, &action, NULL)) perror("SIGTERM diagnostic handler");
  }
#endif
  signal(SIGABRT, host_abort_report);
  /* Register before selecting a launch path, including DEX/NativeActivity. */
  struct sigaction dump_action;
  memset(&dump_action,0,sizeof dump_action);
  dump_action.sa_handler=thread_dump_signal;
  dump_action.sa_flags=SA_RESTART;
  sigemptyset(&dump_action.sa_mask);
  if(sigaction(SIGUSR1,&dump_action,NULL))perror("SIGUSR1 diagnostic handler");
#endif

  /* Descriptors 0, 1 and 2 are always open in an Android process: zygote
   * hands every app /dev/null on stdin and the logger on stdout/stderr, and
   * nothing the app allocates afterwards can land there.  The guest's file
   * descriptors *are* this process's file descriptors, so a closed stdin here
   * is a free descriptor there, and the first pipe() the guest makes comes
   * back as fd 0.
   *
   * That is not a theoretical tidiness argument.  android_native_app_glue
   * keeps its command pipe in android_app, and the loader finds that pipe by
   * scanning the struct for a pair of descriptors that are both FIFOs; a
   * guest whose msgread is fd 0 was skipped, so APP_CMD_INIT_WINDOW never
   * reached android_main, the engine never learned it had a window, and the
   * title ran its pump loop for ever without presenting a frame.  Anything
   * the guest writes to its own stderr would also have gone into that pipe.
   *
   * So open /dev/null over whatever is missing before any of it exists. */
  for (int fd = 0; fd <= 2; ++fd) {
    if (luna_fd_get_cloexec(fd) != -1 || errno != EBADF)
      continue;
#ifdef _WIN32
    const char *null_path = "NUL";
#else
    const char *null_path = "/dev/null";
#endif
    int nul = luna_file_open(null_path, fd == 0 ? O_RDONLY : O_WRONLY, 0);
    if (nul < 0)
      break;
    if (nul != fd) {
      int copied = luna_fd_dup_to(nul, fd, 0);
      luna_fd_close(nul);
      if (copied < 0) break;
    }
    fprintf(stderr, "[loader] fd %d was closed — opened %s on it "
                    "(a guest descriptor must never land on stdin/stdout/stderr)\n",
            fd, null_path);
  }

#ifdef LUNARIA_IOS
  if ((argc == 3 || (argc == 4 && luna_streq(argv[3], "--mach-socket"))) &&
      luna_streq(argv[1], "--ios-xpc-service")) {
    extern int luna_ios_launch_service(const char *, int);
    return luna_ios_launch_service(argv[2], argc == 4);
  }
#endif
  int launch = luna_apk_prepare(&argc, &argv);
  if (launch < 0 && argc == 2 && argv[1][0] != '-') luna_archive_show_failure();
  if (launch) return launch < 0 ? EXIT_FAILURE : EXIT_SUCCESS;

#ifdef LUNARIA_IOS
  if (argc == 2) {
    const char *extension = strrchr(argv[1], '.');
    if (extension && !strcasecmp(extension, ".ipa")) {
      extern int luna_ios_launch(const char *);
      int result = luna_ios_launch(argv[1]);
      if (result) luna_archive_show_failure();
      return result;
    }
  }
#endif
  /* An app's stdin is /dev/null whatever the launcher's was: a tty or a pipe
   * that never closes would block the guest's first read(0) for ever.  Only
   * a launched package is an app process; a bare test module keeps its input. */
  if (getenv("ANDROID_PACKAGE_NAME")) {
#ifdef _WIN32
    const char *null_path = "NUL";
#else
    const char *null_path = "/dev/null";
#endif
    int nul = luna_file_open(null_path, O_RDONLY, 0);
    if (nul >= 0) {
      if (nul != 0) {
        luna_fd_dup_to(nul, 0, 0);
        luna_fd_close(nul);
      }
    }
  }

  printf("loading module: %s\n", argv[1]);

  /* A bare module loaded from the command line — every test under test/ —
   * runs its work on guest pthreads exactly as a game does, so it must be
   * scheduled the same way.  Without this the tests measured the flat-slice
   * path while every real title measured the adaptive one, which made them
   * quietly unrepresentative: test/heap_test.c reported 20,001 instructions
   * a slice, a number no game ever sees.  LUNARIA_THREADS_RUN_ENGINE=0 puts
   * a test back on the flat path to compare the two. */
  {
    const char *e = getenv("LUNARIA_THREADS_RUN_ENGINE");
    arm64_exec_threads_run_engine(!(e && e[0] == '0'));
  }

  /* An ordinary Android application has no native process entry point.
   * ActivityThread starts its Application/Activity bytecode first, and the
   * app loads each JNI library itself with System.loadLibrary().  Requiring
   * an arbitrary .so here inverted that order and also rejected APKs whose
   * alphabetically first helper library had no JNI_OnLoad. */
  if (luna_streq(argv[1], "--apk-process-arm64") ||
      luna_streq(argv[1], "--apk-process-arm32") ||
      luna_streq(argv[1], "--service-process-arm64") ||
      luna_streq(argv[1], "--service-process-arm32")) {
    const int service_process=!strncmp(argv[1],"--service-process-",18);
    const int is_a64 = luna_streq(argv[1], "--apk-process-arm64") || luna_streq(argv[1], "--service-process-arm64");
    if(service_process && (argc!=3 || strcmp(argv[2],"3")))
      errx(EXIT_FAILURE,"component process requires control descriptor 3");
    return run_android_vm(is_a64, service_process ? 3 : -1);
  }

  /* ARM64 ELF: use A64 dynarmic emulation path */
  if (arm64_elf_is_arm64(argv[1])) {
    printf("detected ARM64 ELF — using A64 dynarmic emulation\n");
    luna_os_setenv("GC_DONT_GC", "1", 0);
    luna_os_setenv("GC_MAXIMUM_HEAP_SIZE", "268435456", 0);
    luna_os_setenv("GC_INITIAL_HEAP_SIZE", "67108864",  0);
    static struct jvm jvm;
    jvm_init(&jvm);

    if (arm64_exec_context_init(&jvm) < 0)
      errx(EXIT_FAILURE, "arm64_exec_context_init failed");

    /* Pre-load companion libraries from the same directory */
    {
      char dir[4096], libpath[4096];
      char dep_seen[128][LUNA_GUEST_NAME_MAX + 1] = {{0}};
      size_t dep_seen_n = 0;
      struct stat stbuf;
      snprintf(dir, sizeof(dir), "%s", argv[1]);
      char *slash = strrchr(dir, '/');
      if (slash) *(slash + 1) = '\0';
      else dir[0] = '\0';

      /* Map Android libc's code image only as a pure-code provider.  A
       * process libc is not an ordinary dlopen dependency: bionic's linker
       * bootstraps its main-thread TLS, auxv, allocator and libc globals as
       * one operation before running application constructors.  Running
       * libc.so's constructors here without that bootstrap produced a
       * half-initialised libc (Cross Worlds reached a NULL JavaVM call in
       * UE's fourth constructor).  arm_exec therefore exposes only the
       * audited stateless routines from this image until that process
       * bootstrap exists.  Shared with the APK-process entry. */
      a64_preload_platform_libs();

      /* Relocate dependencies before their consumer, as the Android
       * dynamic linker does.  Loading libc++ directly used to bind its
       * pthread imports to emulator SVC thunks because the platform libc
       * had not entered the ELF global scope yet.  Later DSOs then bound
       * the same names to bionic, producing two incompatible pthread
       * implementations in one process. */
      snprintf(libpath, sizeof(libpath), "%s%s", dir, "libc++_shared.so");
      if (stat(libpath, &stbuf) == 0 && arm64_elf_is_arm64(libpath)) {
        a64_preload_needed(libpath, dir, dep_seen, &dep_seen_n);
        printf("preloading arm64 libc++_shared after dependencies: %s\n",
               libpath);
        arm64_exec_load_library(libpath, 0);
      }
      /* Unity IL2CPP + Frame Pacing (must precede libunity PLT bind) */
      static const char *unity_deps[] = {
        "libil2cpp.so", "libswappywrapper.so", NULL
      };
      for (int k = 0; unity_deps[k]; k++) {
        snprintf(libpath, sizeof(libpath), "%s%s", dir, unity_deps[k]);
        if (stat(libpath, &stbuf) == 0 && arm64_elf_is_arm64(libpath)) {
          printf("preloading arm64 dep: %s\n", libpath);
          arm64_exec_load_library(libpath, 0);
        }
      }
      /* libpsoservice.so and other UE companion libs */
      static const char *ue_deps[] = {
        "libpsoservice.so", "libhwcpipe.so", NULL
      };
      for (int k = 0; ue_deps[k]; k++) {
        snprintf(libpath, sizeof(libpath), "%s%s", dir, ue_deps[k]);
        if (stat(libpath, &stbuf) == 0 && arm64_elf_is_arm64(libpath)) {
          printf("preloading arm64 dep: %s\n", libpath);
          arm64_exec_load_library(libpath, 0);
        }
      }

      /* Finally follow the main ELF's actual dependency graph.  This
       * catches APK-private libraries without title-specific name lists. */
      a64_preload_needed(argv[1], dir, dep_seen, &dep_seen_n);
    }

    if (!arm64_exec_host_egl_init())
      fprintf(stderr, "[loader] early arm64 host EGL init failed\n");

    int jni_ver = arm64_exec_jni_onload(argv[1], &jvm);
    int ret=0;
    if (!process_exit_status(&ret)) {
      if (jni_ver < 0) warnx("arm64_exec_jni_onload failed");
      ret=jni_ver < 0 ? EXIT_FAILURE : run_jni_game_arm64(&jvm);
      (void)process_exit_status(&ret);
    }
    luna_comp_stop();
    arm_exec_begin_shutdown();
    dvm_jni_shutdown();
    arm_exec_shutdown_engines();
    jvm_release(&jvm);
    printf("exiting\n");
    return ret;
  }

  /* ARM 32-bit ELF: use dynarmic emulation path */
  if (arm_elf_is_arm32(argv[1])) {
    printf("detected ARM32 ELF — using dynarmic emulation\n");
    /* Boehm GC の stop-the-world はシグナルでスレッドを止めるが、協調
     * スレッドモデルではシグナル配送がなく suspend ack を永遠に待って
     * ハングする。bdwgc が GC_init で参照する GC_DONT_GC で抑止する
     * (環境変数で明示指定されていれば尊重する)。
     * LUNARIA_GC_ENABLE=1 のときは回収を有効化する（リーク抑止の実験/本対応）。
     * 注意: bdwgc は GC_DONT_GC の「存在」で判定するため、有効化時は
     * setenv せず unsetenv しておく。 */
    if (getenv("LUNARIA_GC_ENABLE"))
      luna_os_unsetenv("GC_DONT_GC");
    else
      luna_os_setenv("GC_DONT_GC", "1", 0);
    /* Boehm GC computes max_heap_size from the 32-bit address space (~4 GB),
     * producing requests of ~3.7 GB which our mmap bump allocator must reject.
     * With zero heap the GC calls GC_scratch_alloc(0) -> ABORT("Bad GET_MEM arg").
     * Cap the heap to 256 MB so the GC gets usable memory without flooding. */
    luna_os_setenv("GC_MAXIMUM_HEAP_SIZE", "268435456", 0); /* 256 MB */
    luna_os_setenv("GC_INITIAL_HEAP_SIZE", "67108864",  0); /* 64 MB */
    static struct jvm jvm;
    jvm_init(&jvm);

    /* ARM context を先に初期化して依存ライブラリをプリロードする。
     * libmono.so のエクスポートシンボルを libunity.so のパッチより先に収集する。 */
    if (arm_exec_context_init(&jvm) < 0)
      errx(EXIT_FAILURE, "arm_exec_context_init failed");

    /* 依存ライブラリを引数より同一ディレクトリから探してロードする */
    {
      char dir[4096], libpath[4096];
      struct stat stbuf;
      snprintf(dir, sizeof(dir), "%s", argv[1]);
      /* dirname相当 (末尾スラッシュまで) */
      char *slash = strrchr(dir, '/');
      if (slash) *(slash + 1) = '\0';
      else dir[0] = '\0';

      /* libmono.so または libmonobdwgc-2.0.so を探してロード */
      static const char *mono_candidates[] = {
        "libmono.so", "libmonobdwgc-2.0.so", NULL
      };
      for (int k = 0; mono_candidates[k]; k++) {
        snprintf(libpath, sizeof(libpath), "%s%s", dir, mono_candidates[k]);
        if (stat(libpath, &stbuf) == 0 && arm_elf_is_arm32(libpath)) {
          printf("preloading mono: %s at base 0x20000000\n", libpath);
          arm_exec_load_library(libpath, 0x20000000u);
          break;
        }
      }
      /* libmain.so はロードしない: 中身は Java の NativeLoader 経由で
       * libunity.so を dlopen するだけのスタブで、エミュレーション環境では
       * NativeLoader 待ちでハングする */

      /* libc++_shared.so -> libil2cpp.so の順 (IL2CPP ゲーム対応) */
      snprintf(libpath, sizeof(libpath), "%s%s", dir, "libc++_shared.so");
      if (stat(libpath, &stbuf) == 0 && arm_elf_is_arm32(libpath)) {
        printf("preloading libc++_shared: %s\n", libpath);
        arm_exec_load_library(libpath, 0);
      }

      /* libil2cpp.so: libunity.so より先にシンボルテーブルへ登録 */
      snprintf(libpath, sizeof(libpath), "%s%s", dir, "libil2cpp.so");
      if (stat(libpath, &stbuf) == 0 && arm_elf_is_arm32(libpath)) {
        printf("preloading il2cpp: %s\n", libpath);
        arm_exec_load_library(libpath, 0);
      }

      /* libswappywrapper.so (Android Frame Pacing): libunity.so が SwappyGL_* を
       * 呼ぶため、先にロードして PLT を解決しておかないと NULL 呼び出しになる */
      snprintf(libpath, sizeof(libpath), "%s%s", dir, "libswappywrapper.so");
      if (stat(libpath, &stbuf) == 0 && arm_elf_is_arm32(libpath)) {
        printf("preloading swappywrapper: %s\n", libpath);
        arm_exec_load_library(libpath, 0);
      }

      /* UE4 companion libs (DT_NEEDED of libUE4.so / optional plugins) */
      static const char *ue4_deps[] = {
        "libplaycore.so", "libhwcpipe.so", "libtry-alloc-lib.so",
        "libOVRPlugin.so", "libvrapi.so", NULL
      };
      for (int k = 0; ue4_deps[k]; k++) {
        snprintf(libpath, sizeof(libpath), "%s%s", dir, ue4_deps[k]);
        if (stat(libpath, &stbuf) == 0 && arm_elf_is_arm32(libpath)) {
          printf("preloading UE4 dep: %s\n", libpath);
          arm_exec_load_library(libpath, 0);
        }
      }
    }

    /* ホスト側 EGL/GLES2 コンテキストを libunity.so の INIT_ARRAY / JNI_OnLoad よりも
     * 前に作成する。Unity の INIT_ARRAY コンストラクタが eglGetCurrentContext() を
     * チェックして EGL 準備済みなら eglGetProcAddress() で GL 関数ポインタを取得する
     * ため、ここで初期化しておく必要がある。 */
    if (!arm_exec_host_egl_init())
      fprintf(stderr, "[loader] early host EGL init failed\n");

    /* メインライブラリ (libunity.so) をロード & JNI_OnLoad 実行 */
    int jni_ver = arm_exec_jni_onload(argv[1], &jvm);
    int ret=0;
    if (!process_exit_status(&ret)) {
      if (jni_ver < 0) warnx("arm_exec_jni_onload failed");
      ret=jni_ver < 0 ? EXIT_FAILURE : run_jni_game_arm(&jvm);
      (void)process_exit_status(&ret);
    }
    luna_comp_stop();
    arm_exec_begin_shutdown();
    dvm_jni_shutdown();
    arm_exec_shutdown_engines();
    jvm_release(&jvm);
    printf("exiting\n");
    return ret;
  }

  {
    char abs[PATH_MAX], paths[4096];
    if (!luna_file_realpath(argv[1], abs, sizeof abs))
      snprintf(abs, sizeof abs, "%s", argv[1]);
    snprintf(paths, sizeof(paths), "%s", dirname(abs));
    dl_parse_library_path(paths, ":");
  }

  void *handle;
  if (!(handle = bionic_dlopen(argv[1], RTLD_LOCAL | RTLD_NOW)))
    errx(EXIT_FAILURE, "dlopen failed: %s", bionic_dlerror());

  struct {
    union {
      void *ptr;
      jint (*fun)(void*, void*);
    } JNI_OnLoad;

    union {
      void *ptr;
    } start;
  } entry = {0};

  {
    union {
      char bytes[sizeof(Elf32_Ehdr)];
      Elf32_Ehdr hdr;
    } elf;

    FILE *f;
    if (!(f = fopen(argv[1], "rb")))
      err(EXIT_FAILURE, "fopen(%s)", argv[1]);

    if (fread(elf.bytes, 1, sizeof(elf.bytes), f) != sizeof(elf.bytes)) {
      fclose(f);
      err(EXIT_FAILURE, "fread(%s)", argv[1]);
    }
    fclose(f);

    struct soinfo *si = handle;
    if (elf.hdr.e_entry)
      entry.start.ptr = (void*)(intptr_t)(si->base + elf.hdr.e_entry);
  }

  int ret = EXIT_FAILURE;
  if (entry.start.ptr) {
    printf("jumping to %p\n", entry.start.ptr);
    raw_start(entry.start.ptr, argc - 1, &argv[1]);
  } else if ((entry.JNI_OnLoad.ptr = bionic_dlsym(handle, "JNI_OnLoad"))) {
    static struct jvm jvm;
    jvm_init(&jvm);
    entry.JNI_OnLoad.fun(&jvm.vm, NULL);
    ret = run_jni_game(&jvm);
    luna_comp_stop();
    arm_exec_begin_shutdown();
    dvm_jni_shutdown();
    arm_exec_shutdown_engines();
    jvm_release(&jvm);
  } else {
    warnx("no entrypoint found in %s", argv[1]);
  }

  dvm_jni_report();
  /* The guest is done; stop the engines before anything static goes away. */
  arm_exec_shutdown_engines();
  printf("unloading module: %s\n", argv[1]);
  bionic_dlclose(handle);
  printf("exiting\n");
  return ret;
}

#ifdef _WIN32
/* Decode Windows arguments losslessly, including drag-and-drop Unicode paths. */
int wmain(int argc, wchar_t *wide_argv[])
{
  const char *vpn = getenv("LUNARIA_HOST_VPN");
  luna_vpn_init(vpn && luna_streq(vpn, "1"));
  char **argv = calloc((size_t)argc + 1, sizeof *argv);
  if (!argv) return EXIT_FAILURE;
  for (int i = 0; i < argc; i++) {
    int n = WideCharToMultiByte(CP_UTF8, 0, wide_argv[i], -1, NULL, 0, NULL, NULL);
    if (!n || !(argv[i] = malloc((size_t)n)) ||
        !WideCharToMultiByte(CP_UTF8, 0, wide_argv[i], -1, argv[i], n, NULL, NULL)) {
      for (int j = 0; j <= i; j++) free(argv[j]);
      free(argv);
      return EXIT_FAILURE;
    }
  }
  int result = EXIT_FAILURE;
  if (argc == 3 && (luna_streq(argv[1], "--service-process-arm64") ||
                    luna_streq(argv[1], "--service-process-arm32"))) {
    int error = luna_process_win_prepare_child();
    if (error) {
      fprintf(stderr, "[service-process] inherited Windows pipe: %s\n",strerror(-error));
      goto done;
    }
  }
  result = lunaria_main(argc, (const char **)argv);
done:
  for (int i = 0; i < argc; i++) free(argv[i]);
  free(argv);
  return result;
}
#endif

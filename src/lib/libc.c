/*
 * Copyright © 2026 Yuichiro Nakada / Project Lunaria
 *
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/.
 */

#include <fcntl.h>
#include <unistd.h>
#include <stdint.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <signal.h>
#include <limits.h>
#include <math.h>
#include <dirent.h>
#include <assert.h>
#include <errno.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/syscall.h>
#include <sys/user.h> /* may define PAGE_SIZE on x86; aarch64 glibc omits it */
#include <netdb.h> // h_errno
#include "linker/linker_debug.h"

/* Bionic guests and linker.h use a fixed 4 KiB page. Do not inherit the host
 * PAGE_SIZE: aarch64 glibc leaves it undefined (variable page size), and a
 * 16/64 KiB host page would be wrong for the guest ABI. */
#undef PAGE_SIZE
#undef PAGE_SHIFT
#define PAGE_SIZE 4096
#define PAGE_SHIFT 12

struct bionic_dirent {
  uint64_t d_ino;
  int64_t d_off;
  unsigned short d_reclen;
  unsigned char d_type;
  char d_name[256];
};

#if defined(ANDROID_X86_LINKER) || defined(ANDROID_X86_64_LINKER)
typedef unsigned long bionic_sigset_t;
struct bionic_sigaction {
  union {
    void (*bsa_handler)(int);
    void (*bsa_sigaction)(int, void*, void*);
  };
  bionic_sigset_t sa_mask;
  int sa_flags;
  void (*sa_restorer)(void);
};
#else
#  error "not implemented for this platform"
#endif

// Stuff that doesn't exist in glibc

#define PROP_NAME_MAX   32
#define PROP_VALUE_MAX  92

int
__system_property_get(const char *name, char *value)
{
  verbose("%s", name);

  /* Keep this in step with lunaria_sdk_int() in libjvm.so: libc.so is loaded
   * by the guest linker and cannot call into it, but a guest that reads the
   * property here and Build.VERSION.SDK_INT there must not get two different
   * platforms.  (It used to answer 15 — Android 4.0 — while everything else
   * said 31.)  See jvm.h for LUNARIA_SDK_INT. */
  if (!strcmp(name, "ro.build.version.sdk")) {
    const char *e = getenv("LUNARIA_SDK_INT");
    long v = (e && *e) ? strtol(e, NULL, 10) : 0;
    if (v < 1 || v > 99) v = 31; /* LUNARIA_SDK_INT_DEFAULT */
    return snprintf(value, PROP_VALUE_MAX, "%ld", v);
  }

  *value = 0;
  return 0;
}

pid_t
gettid(void)
{
  return syscall(SYS_gettid);
}

int
tgkill(int tgid, int tid, int sig)
{
  verbose("%d, %d, %d", tgid, tid, sig);
  return syscall(SYS_tgkill, tgid, tid, sig);
}

int
tkill(int tid, int sig)
{
  verbose("%d, %d", tid, sig);
  return syscall(SYS_tkill, tid, sig);
}

// Stuff needed for runtime compatibility, but not neccessary for linking
// Also stuff that exists in glibc, but needs to be wrapped for runtime compatibility

// Some defines from app-stdio.c as per GNU linker's manual for --wrap:
//    You may wish to provide a __real_malloc function as well, so that links without the
//    --wrap option will succeed. If you do this, you should not put the definition of
//    __real_malloc in the same file as __wrap_malloc; if you do, the assembler may resolve
//    the call before the linker has a chance to wrap it to malloc.

size_t __real_IO_file_xsputn(FILE *f, const void *buf, size_t n) {
  return 0;
}

/* ---- Bionic character classification and case conversion ---- */
#define C_TYPE_NUM_CHARS 256

#define _U 0x01
#define _L 0x02
#define _D 0x04
#define _S 0x08
#define _P 0x10
#define _C 0x20
#define _X 0x40
#define _B 0x80
#define _R (_P|_U|_L|_D|_B)
#define _A (_L|_U)

/* _N was added to NDK r10 and is expected by gnu-libstdc++ */
#define _N _D

static const char ctype[1 + C_TYPE_NUM_CHARS] = {
  0,
  _C,  _C, _C, _C, _C, _C, _C, _C,
  _C,  _C|_S,  _C|_S,  _C|_S,  _C|_S,  _C|_S,  _C, _C,
  _C,  _C, _C, _C, _C, _C, _C, _C,
  _C,  _C, _C, _C, _C, _C, _C, _C,
  _S|(char)_B, _P, _P, _P, _P, _P, _P, _P,
  _P,  _P, _P, _P, _P, _P, _P, _P,
  _N,  _N, _N, _N, _N, _N, _N, _N,
  _N,  _N, _P, _P, _P, _P, _P, _P,
  _P,  _U|_X,  _U|_X,  _U|_X,  _U|_X,  _U|_X,  _U|_X,  _U,
  _U,  _U, _U, _U, _U, _U, _U, _U,
  _U,  _U, _U, _U, _U, _U, _U, _U,
  _U,  _U, _U, _P, _P, _P, _P, _P,
  _P,  _L|_X,  _L|_X,  _L|_X,  _L|_X,  _L|_X,  _L|_X,  _L,
  _L,  _L, _L, _L, _L, _L, _L, _L,
  _L,  _L, _L, _L, _L, _L, _L, _L,
  _L,  _L, _L, _P, _P, _P, _P, _C,

  0,  0,  0,  0,  0,  0,  0,  0, /* 80 */
  0,  0,  0,  0,  0,  0,  0,  0, /* 88 */
  0,  0,  0,  0,  0,  0,  0,  0, /* 90 */
  0,  0,  0,  0,  0,  0,  0,  0, /* 98 */
  0,  0,  0,  0,  0,  0,  0,  0, /* A0 */
  0,  0,  0,  0,  0,  0,  0,  0, /* A8 */
  0,  0,  0,  0,  0,  0,  0,  0, /* B0 */
  0,  0,  0,  0,  0,  0,  0,  0, /* B8 */
  0,  0,  0,  0,  0,  0,  0,  0, /* C0 */
  0,  0,  0,  0,  0,  0,  0,  0, /* C8 */
  0,  0,  0,  0,  0,  0,  0,  0, /* D0 */
  0,  0,  0,  0,  0,  0,  0,  0, /* D8 */
  0,  0,  0,  0,  0,  0,  0,  0, /* E0 */
  0,  0,  0,  0,  0,  0,  0,  0, /* E8 */
  0,  0,  0,  0,  0,  0,  0,  0, /* F0 */
  0,  0,  0,  0,  0,  0,  0,  0  /* F8 */
};

const char *bionic__ctype_ = ctype;

static const short tolower_tab[1 + C_TYPE_NUM_CHARS] = {
  EOF,
  0x00,  0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07,
  0x08,  0x09, 0x0a, 0x0b, 0x0c, 0x0d, 0x0e, 0x0f,
  0x10,  0x11, 0x12, 0x13, 0x14, 0x15, 0x16, 0x17,
  0x18,  0x19, 0x1a, 0x1b, 0x1c, 0x1d, 0x1e, 0x1f,
  0x20,  0x21, 0x22, 0x23, 0x24, 0x25, 0x26, 0x27,
  0x28,  0x29, 0x2a, 0x2b, 0x2c, 0x2d, 0x2e, 0x2f,
  0x30,  0x31, 0x32, 0x33, 0x34, 0x35, 0x36, 0x37,
  0x38,  0x39, 0x3a, 0x3b, 0x3c, 0x3d, 0x3e, 0x3f,
  0x40,  'a',  'b',  'c',  'd',  'e',  'f',  'g',
  'h', 'i',  'j',  'k',  'l',  'm',  'n',  'o',
  'p', 'q',  'r',  's',  't',  'u',  'v',  'w',
  'x', 'y',  'z',  0x5b, 0x5c, 0x5d, 0x5e, 0x5f,
  0x60,  0x61, 0x62, 0x63, 0x64, 0x65, 0x66, 0x67,
  0x68,  0x69, 0x6a, 0x6b, 0x6c, 0x6d, 0x6e, 0x6f,
  0x70,  0x71, 0x72, 0x73, 0x74, 0x75, 0x76, 0x77,
  0x78,  0x79, 0x7a, 0x7b, 0x7c, 0x7d, 0x7e, 0x7f,
  0x80,  0x81, 0x82, 0x83, 0x84, 0x85, 0x86, 0x87,
  0x88,  0x89, 0x8a, 0x8b, 0x8c, 0x8d, 0x8e, 0x8f,
  0x90,  0x91, 0x92, 0x93, 0x94, 0x95, 0x96, 0x97,
  0x98,  0x99, 0x9a, 0x9b, 0x9c, 0x9d, 0x9e, 0x9f,
  0xa0,  0xa1, 0xa2, 0xa3, 0xa4, 0xa5, 0xa6, 0xa7,
  0xa8,  0xa9, 0xaa, 0xab, 0xac, 0xad, 0xae, 0xaf,
  0xb0,  0xb1, 0xb2, 0xb3, 0xb4, 0xb5, 0xb6, 0xb7,
  0xb8,  0xb9, 0xba, 0xbb, 0xbc, 0xbd, 0xbe, 0xbf,
  0xc0,  0xc1, 0xc2, 0xc3, 0xc4, 0xc5, 0xc6, 0xc7,
  0xc8,  0xc9, 0xca, 0xcb, 0xcc, 0xcd, 0xce, 0xcf,
  0xd0,  0xd1, 0xd2, 0xd3, 0xd4, 0xd5, 0xd6, 0xd7,
  0xd8,  0xd9, 0xda, 0xdb, 0xdc, 0xdd, 0xde, 0xdf,
  0xe0,  0xe1, 0xe2, 0xe3, 0xe4, 0xe5, 0xe6, 0xe7,
  0xe8,  0xe9, 0xea, 0xeb, 0xec, 0xed, 0xee, 0xef,
  0xf0,  0xf1, 0xf2, 0xf3, 0xf4, 0xf5, 0xf6, 0xf7,
  0xf8,  0xf9, 0xfa, 0xfb, 0xfc, 0xfd, 0xfe, 0xff
};

const short *bionic__tolower_tab_ = tolower_tab;

static const short toupper_tab[1 + C_TYPE_NUM_CHARS] = {
  EOF,
  0x00,  0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07,
  0x08,  0x09, 0x0a, 0x0b, 0x0c, 0x0d, 0x0e, 0x0f,
  0x10,  0x11, 0x12, 0x13, 0x14, 0x15, 0x16, 0x17,
  0x18,  0x19, 0x1a, 0x1b, 0x1c, 0x1d, 0x1e, 0x1f,
  0x20,  0x21, 0x22, 0x23, 0x24, 0x25, 0x26, 0x27,
  0x28,  0x29, 0x2a, 0x2b, 0x2c, 0x2d, 0x2e, 0x2f,
  0x30,  0x31, 0x32, 0x33, 0x34, 0x35, 0x36, 0x37,
  0x38,  0x39, 0x3a, 0x3b, 0x3c, 0x3d, 0x3e, 0x3f,
  0x40,  0x41, 0x42, 0x43, 0x44, 0x45, 0x46, 0x47,
  0x48,  0x49, 0x4a, 0x4b, 0x4c, 0x4d, 0x4e, 0x4f,
  0x50,  0x51, 0x52, 0x53, 0x54, 0x55, 0x56, 0x57,
  0x58,  0x59, 0x5a, 0x5b, 0x5c, 0x5d, 0x5e, 0x5f,
  0x60,  'A',  'B',  'C',  'D',  'E',  'F',  'G',
  'H', 'I',  'J',  'K',  'L',  'M',  'N',  'O',
  'P', 'Q',  'R',  'S',  'T',  'U',  'V',  'W',
  'X', 'Y',  'Z',  0x7b, 0x7c, 0x7d, 0x7e, 0x7f,
  0x80,  0x81, 0x82, 0x83, 0x84, 0x85, 0x86, 0x87,
  0x88,  0x89, 0x8a, 0x8b, 0x8c, 0x8d, 0x8e, 0x8f,
  0x90,  0x91, 0x92, 0x93, 0x94, 0x95, 0x96, 0x97,
  0x98,  0x99, 0x9a, 0x9b, 0x9c, 0x9d, 0x9e, 0x9f,
  0xa0,  0xa1, 0xa2, 0xa3, 0xa4, 0xa5, 0xa6, 0xa7,
  0xa8,  0xa9, 0xaa, 0xab, 0xac, 0xad, 0xae, 0xaf,
  0xb0,  0xb1, 0xb2, 0xb3, 0xb4, 0xb5, 0xb6, 0xb7,
  0xb8,  0xb9, 0xba, 0xbb, 0xbc, 0xbd, 0xbe, 0xbf,
  0xc0,  0xc1, 0xc2, 0xc3, 0xc4, 0xc5, 0xc6, 0xc7,
  0xc8,  0xc9, 0xca, 0xcb, 0xcc, 0xcd, 0xce, 0xcf,
  0xd0,  0xd1, 0xd2, 0xd3, 0xd4, 0xd5, 0xd6, 0xd7,
  0xd8,  0xd9, 0xda, 0xdb, 0xdc, 0xdd, 0xde, 0xdf,
  0xe0,  0xe1, 0xe2, 0xe3, 0xe4, 0xe5, 0xe6, 0xe7,
  0xe8,  0xe9, 0xea, 0xeb, 0xec, 0xed, 0xee, 0xef,
  0xf0,  0xf1, 0xf2, 0xf3, 0xf4, 0xf5, 0xf6, 0xf7,
  0xf8,  0xf9, 0xfa, 0xfb, 0xfc, 0xfd, 0xfe, 0xff
};

const short *bionic__toupper_tab_ = toupper_tab;

#undef _U
#undef _L
#undef _D
#undef _S
#undef _P
#undef _C
#undef _X
#undef _B
#undef _R
#undef _A
#undef _N
#undef C_TYPE_NUM_CHARS

const unsigned int bionic___page_size = PAGE_SIZE;

__attribute_const__ int*
bionic___errno(void)
{
  return __errno_location();
}

__attribute_const__ int*
bionic___get_h_errno(void)
{
  return &h_errno;
}

int
bionic_execv(const char *pathname, char *const argv[])
{
  verbose("%s", pathname);
  char const* args[255];
  size_t i = 0;
  args[i++] = "/proc/self/exe";
  args[i++] = pathname;
  for (const size_t x = i; i < sizeof(args) - 1 && argv[i - x]; ++i) args[i] = argv[i - x];
  assert(argv[i] == NULL);
  args[i] = NULL;
  return execv("/proc/self/exe", (char*const*)args);
}

int
bionic_stat(const char *restrict path, struct stat *restrict buf)
{
  verbose("%s", path);
  return stat(path, buf);
}

int
bionic_lstat(const char *restrict path, struct stat *restrict buf)
{
  verbose("%s", path);
  return lstat(path, buf);
}

int
bionic_fstat(int fd, struct stat *buf)
{
  verbose("%d", fd);
  return fstat(fd, buf);
}

int
bionic_fstatat(int dirfd, const char *pathname, void *buf, int flags)
{
  verbose("%d, %s", dirfd, pathname);
  return fstatat(dirfd, pathname, buf, flags);
}

static void
glibc_dirent_to_bionic_dirent(const struct dirent *de, struct bionic_dirent *bde)
{
  assert(bde && de);
  *bde = (struct bionic_dirent) {
    .d_ino = de->d_ino,
    .d_off = de->d_off,
    .d_reclen = de->d_reclen,
    .d_type = de->d_type,
  };
  _Static_assert(sizeof(bde->d_name) >= sizeof(de->d_name), "bionic_dirent can't hold dirent's d_name");
  memcpy(bde->d_name, de->d_name, sizeof(bde->d_name));
}

struct bionic_dirent*
bionic_readdir(DIR *dirp)
{
  assert(dirp);
  static struct bionic_dirent bde;
  struct dirent *de;
  if (!(de = readdir(dirp)))
    return NULL;
  glibc_dirent_to_bionic_dirent(de, &bde);
  return &bde;
}

int
bionic_readdir_r(DIR *dirp, struct bionic_dirent *entry, struct bionic_dirent **result)
{
  assert(dirp && entry && result);
  struct dirent de, *der = NULL;

  int ret;
  if ((ret = readdir_r(dirp, &de, &der)) != 0 || !der) {
    *result = NULL;
    return ret;
  }

  glibc_dirent_to_bionic_dirent(der, entry);
  *result = entry;
  return 0;
}

// Need to wrap bunch of signal crap
// https://android.googlesource.com/platform/bionic/+/master/docs/32-bit-abi.md

int
bionic_sigaddset(const bionic_sigset_t *set, int sig)
{
  unsigned long *local_set = (unsigned long*)set;
  if (!set || sig < 1 || sig > (int)(8 * (int)sizeof(*set))) {
    errno = EINVAL;
    return -1;
  }
  int bit = sig - 1;
  local_set[bit / LONG_BIT] |= 1UL << (bit % LONG_BIT);
  return 0;
}

int
bionic_sigismember(const bionic_sigset_t *set, int sig)
{
  const unsigned long *local_set = (const unsigned long*)set;
  if (!set || sig < 1 || sig > (int)(8 * (int)sizeof(*set))) {
    errno = EINVAL;
    return -1;
  }
  int bit = sig - 1;
  return (int)((local_set[bit / LONG_BIT] >> (bit % LONG_BIT)) & 1);
}

int
bionic_sigaction(int sig, const struct bionic_sigaction *restrict act, struct bionic_sigaction *restrict oact)
{
  verbose("%d, %p, %p", sig, (void*)act, (void*)oact);

  // THREAD_SIGNAL on android used by libbacktrace
  if (sig == 33)
    sig = SIGRTMIN;

  struct sigaction goact = {0}, gact = {0};
  if (act) {
    gact.sa_handler = act->bsa_handler;
    gact.sa_flags = act->sa_flags;
    gact.sa_restorer = act->sa_restorer;

    // delete reserved signals
    // 32 (__SIGRTMIN + 0)        POSIX timers
    // 33 (__SIGRTMIN + 1)        libbacktrace
    // 34 (__SIGRTMIN + 2)        libcore
    // 35 (__SIGRTMIN + 3)        debuggerd -b
    assert(35 < SIGRTMAX);
    for (int signo = 35; signo < SIGRTMAX; ++signo) {
      if (bionic_sigismember(&act->sa_mask, signo))
        sigaddset(&gact.sa_mask, signo);
    }
  }

  const int ret = sigaction(sig, (act ? &gact : NULL), (oact ? &goact : NULL));

  if (oact) {
    *oact = (struct bionic_sigaction) {
      0
    };
    oact->bsa_handler = goact.sa_handler;
    oact->sa_flags = goact.sa_flags;
    oact->sa_restorer = goact.sa_restorer;

    for (int signo = SIGRTMIN + 3; signo < SIGRTMAX; ++signo) {
      if (sigismember(&goact.sa_mask, signo))
        bionic_sigaddset(&oact->sa_mask, signo);
    }
  }

  return ret;
}

int
bionic___isfinitef(float f)
{
  return isfinite(f);
}

int
bionic___isfinite(float f)
{
  return isfinite(f);
}

void
bionic___assert2(const char* file, int line, const char* function, const char* failed_expression)
{
  fprintf(stderr, "%s:%d: %s: assertion \"%s\" failed\n", file, line, function, failed_expression);
  abort();
}

uintptr_t bionic___stack_chk_guard = 4;

__attribute__((noreturn)) void
bionic___stack_chk_fail(void)
{
  abort();
}

size_t
bionic___strlen_chk(const char *s, size_t s_len)
{
  const size_t ret = strlen(s);
  if (__builtin_expect(ret >= s_len, 0)) {
    fprintf(stderr, "*** strlen read overflow detected ***\n");
    abort();
  }
  return ret;
}

size_t
bionic___fwrite_chk(const void * __restrict buf, size_t size, size_t count, FILE * __restrict stream, size_t buf_size)
{
  size_t total;
  if (__builtin_expect(__builtin_mul_overflow(size, count, &total), 0)) {
    // overflow: trigger the error path in fwrite
    return fwrite(buf, size, count, stream);
  }

  if (__builtin_expect(total > buf_size, 0)) {
    fprintf(stderr, "*** fwrite read overflow detected ***\n");
    abort();
  }

  return fwrite(buf, size, count, stream);
}

char*
bionic___strchr_chk(const char* p, int ch, size_t s_len)
{
  for (;; ++p, s_len--) {
    if (__builtin_expect(s_len == 0, 0)) {
      fprintf(stderr, "*** strchr buffer overrun detected ***\n");
      abort();
    }

    if (*p == ch)
      return (char*)p;
    else if (!*p)
      return NULL;
  }
  assert(0 && "should not happen");
}

char*
bionic___strrchr_chk(const char* p, int ch, size_t s_len)
{
  const char *save;
  for (save = NULL;; ++p, s_len--) {
    if (__builtin_expect(s_len == 0, 0)) {
      fprintf(stderr, "*** strchr buffer overrun detected ***\n");
      abort();
    }

    if (*p == ch)
      save = p;
    else if (!*p)
      return (char*)save;
  }
  assert(0 && "should not happen");
}

/* ---- Bionic sysconf constants ---- */
// generated with:
// grep '^#define _SC' | awk 'BEGIN { print "static inline int\nbionic_sysconf_to_glibc_sysconf(int name)\n{\n   switch (name) {" } { printf "#ifdef %s\n      case %s: return %s;\n#endif\n", $2, $3, $2 } END { print "      default:\n         fprintf(stderr, \"sysconf constant (%d) is not mapped\\n\", name);\n      abort();\n   }\n   return 0xFFFF;\n}" }'
// from bionic's bits/sysconf.h

static inline int
bionic_sysconf_to_glibc_sysconf(int name)
{
  switch (name) {
#ifdef _SC_ARG_MAX
  case 0x0000:
    return _SC_ARG_MAX;
#endif
#ifdef _SC_BC_BASE_MAX
  case 0x0001:
    return _SC_BC_BASE_MAX;
#endif
#ifdef _SC_BC_DIM_MAX
  case 0x0002:
    return _SC_BC_DIM_MAX;
#endif
#ifdef _SC_BC_SCALE_MAX
  case 0x0003:
    return _SC_BC_SCALE_MAX;
#endif
#ifdef _SC_BC_STRING_MAX
  case 0x0004:
    return _SC_BC_STRING_MAX;
#endif
#ifdef _SC_CHILD_MAX
  case 0x0005:
    return _SC_CHILD_MAX;
#endif
#ifdef _SC_CLK_TCK
  case 0x0006:
    return _SC_CLK_TCK;
#endif
#ifdef _SC_COLL_WEIGHTS_MAX
  case 0x0007:
    return _SC_COLL_WEIGHTS_MAX;
#endif
#ifdef _SC_EXPR_NEST_MAX
  case 0x0008:
    return _SC_EXPR_NEST_MAX;
#endif
#ifdef _SC_LINE_MAX
  case 0x0009:
    return _SC_LINE_MAX;
#endif
#ifdef _SC_NGROUPS_MAX
  case 0x000a:
    return _SC_NGROUPS_MAX;
#endif
#ifdef _SC_OPEN_MAX
  case 0x000b:
    return _SC_OPEN_MAX;
#endif
#ifdef _SC_PASS_MAX
  case 0x000c:
    return _SC_PASS_MAX;
#endif
#ifdef _SC_2_C_BIND
  case 0x000d:
    return _SC_2_C_BIND;
#endif
#ifdef _SC_2_C_DEV
  case 0x000e:
    return _SC_2_C_DEV;
#endif
#ifdef _SC_2_C_VERSION
  case 0x000f:
    return _SC_2_C_VERSION;
#endif
#ifdef _SC_2_CHAR_TERM
  case 0x0010:
    return _SC_2_CHAR_TERM;
#endif
#ifdef _SC_2_FORT_DEV
  case 0x0011:
    return _SC_2_FORT_DEV;
#endif
#ifdef _SC_2_FORT_RUN
  case 0x0012:
    return _SC_2_FORT_RUN;
#endif
#ifdef _SC_2_LOCALEDEF
  case 0x0013:
    return _SC_2_LOCALEDEF;
#endif
#ifdef _SC_2_SW_DEV
  case 0x0014:
    return _SC_2_SW_DEV;
#endif
#ifdef _SC_2_UPE
  case 0x0015:
    return _SC_2_UPE;
#endif
#ifdef _SC_2_VERSION
  case 0x0016:
    return _SC_2_VERSION;
#endif
#ifdef _SC_JOB_CONTROL
  case 0x0017:
    return _SC_JOB_CONTROL;
#endif
#ifdef _SC_SAVED_IDS
  case 0x0018:
    return _SC_SAVED_IDS;
#endif
#ifdef _SC_VERSION
  case 0x0019:
    return _SC_VERSION;
#endif
#ifdef _SC_RE_DUP_MAX
  case 0x001a:
    return _SC_RE_DUP_MAX;
#endif
#ifdef _SC_STREAM_MAX
  case 0x001b:
    return _SC_STREAM_MAX;
#endif
#ifdef _SC_TZNAME_MAX
  case 0x001c:
    return _SC_TZNAME_MAX;
#endif
#ifdef _SC_XOPEN_CRYPT
  case 0x001d:
    return _SC_XOPEN_CRYPT;
#endif
#ifdef _SC_XOPEN_ENH_I18N
  case 0x001e:
    return _SC_XOPEN_ENH_I18N;
#endif
#ifdef _SC_XOPEN_SHM
  case 0x001f:
    return _SC_XOPEN_SHM;
#endif
#ifdef _SC_XOPEN_VERSION
  case 0x0020:
    return _SC_XOPEN_VERSION;
#endif
#ifdef _SC_XOPEN_XCU_VERSION
  case 0x0021:
    return _SC_XOPEN_XCU_VERSION;
#endif
#ifdef _SC_XOPEN_REALTIME
  case 0x0022:
    return _SC_XOPEN_REALTIME;
#endif
#ifdef _SC_XOPEN_REALTIME_THREADS
  case 0x0023:
    return _SC_XOPEN_REALTIME_THREADS;
#endif
#ifdef _SC_XOPEN_LEGACY
  case 0x0024:
    return _SC_XOPEN_LEGACY;
#endif
#ifdef _SC_ATEXIT_MAX
  case 0x0025:
    return _SC_ATEXIT_MAX;
#endif
#ifdef _SC_IOV_MAX
  case 0x0026:
    return _SC_IOV_MAX;
#endif
#ifdef _SC_PAGESIZE
  case 0x0027:
    return _SC_PAGESIZE;
#endif
#ifdef _SC_PAGE_SIZE
  case 0x0028:
    return _SC_PAGE_SIZE;
#endif
#ifdef _SC_XOPEN_UNIX
  case 0x0029:
    return _SC_XOPEN_UNIX;
#endif
#ifdef _SC_XBS5_ILP32_OFF32
  case 0x002a:
    return _SC_XBS5_ILP32_OFF32;
#endif
#ifdef _SC_XBS5_ILP32_OFFBIG
  case 0x002b:
    return _SC_XBS5_ILP32_OFFBIG;
#endif
#ifdef _SC_XBS5_LP64_OFF64
  case 0x002c:
    return _SC_XBS5_LP64_OFF64;
#endif
#ifdef _SC_XBS5_LPBIG_OFFBIG
  case 0x002d:
    return _SC_XBS5_LPBIG_OFFBIG;
#endif
#ifdef _SC_AIO_LISTIO_MAX
  case 0x002e:
    return _SC_AIO_LISTIO_MAX;
#endif
#ifdef _SC_AIO_MAX
  case 0x002f:
    return _SC_AIO_MAX;
#endif
#ifdef _SC_AIO_PRIO_DELTA_MAX
  case 0x0030:
    return _SC_AIO_PRIO_DELTA_MAX;
#endif
#ifdef _SC_DELAYTIMER_MAX
  case 0x0031:
    return _SC_DELAYTIMER_MAX;
#endif
#ifdef _SC_MQ_OPEN_MAX
  case 0x0032:
    return _SC_MQ_OPEN_MAX;
#endif
#ifdef _SC_MQ_PRIO_MAX
  case 0x0033:
    return _SC_MQ_PRIO_MAX;
#endif
#ifdef _SC_RTSIG_MAX
  case 0x0034:
    return _SC_RTSIG_MAX;
#endif
#ifdef _SC_SEM_NSEMS_MAX
  case 0x0035:
    return _SC_SEM_NSEMS_MAX;
#endif
#ifdef _SC_SEM_VALUE_MAX
  case 0x0036:
    return _SC_SEM_VALUE_MAX;
#endif
#ifdef _SC_SIGQUEUE_MAX
  case 0x0037:
    return _SC_SIGQUEUE_MAX;
#endif
#ifdef _SC_TIMER_MAX
  case 0x0038:
    return _SC_TIMER_MAX;
#endif
#ifdef _SC_ASYNCHRONOUS_IO
  case 0x0039:
    return _SC_ASYNCHRONOUS_IO;
#endif
#ifdef _SC_FSYNC
  case 0x003a:
    return _SC_FSYNC;
#endif
#ifdef _SC_MAPPED_FILES
  case 0x003b:
    return _SC_MAPPED_FILES;
#endif
#ifdef _SC_MEMLOCK
  case 0x003c:
    return _SC_MEMLOCK;
#endif
#ifdef _SC_MEMLOCK_RANGE
  case 0x003d:
    return _SC_MEMLOCK_RANGE;
#endif
#ifdef _SC_MEMORY_PROTECTION
  case 0x003e:
    return _SC_MEMORY_PROTECTION;
#endif
#ifdef _SC_MESSAGE_PASSING
  case 0x003f:
    return _SC_MESSAGE_PASSING;
#endif
#ifdef _SC_PRIORITIZED_IO
  case 0x0040:
    return _SC_PRIORITIZED_IO;
#endif
#ifdef _SC_PRIORITY_SCHEDULING
  case 0x0041:
    return _SC_PRIORITY_SCHEDULING;
#endif
#ifdef _SC_REALTIME_SIGNALS
  case 0x0042:
    return _SC_REALTIME_SIGNALS;
#endif
#ifdef _SC_SEMAPHORES
  case 0x0043:
    return _SC_SEMAPHORES;
#endif
#ifdef _SC_SHARED_MEMORY_OBJECTS
  case 0x0044:
    return _SC_SHARED_MEMORY_OBJECTS;
#endif
#ifdef _SC_SYNCHRONIZED_IO
  case 0x0045:
    return _SC_SYNCHRONIZED_IO;
#endif
#ifdef _SC_TIMERS
  case 0x0046:
    return _SC_TIMERS;
#endif
#ifdef _SC_GETGR_R_SIZE_MAX
  case 0x0047:
    return _SC_GETGR_R_SIZE_MAX;
#endif
#ifdef _SC_GETPW_R_SIZE_MAX
  case 0x0048:
    return _SC_GETPW_R_SIZE_MAX;
#endif
#ifdef _SC_LOGIN_NAME_MAX
  case 0x0049:
    return _SC_LOGIN_NAME_MAX;
#endif
#ifdef _SC_THREAD_DESTRUCTOR_ITERATIONS
  case 0x004a:
    return _SC_THREAD_DESTRUCTOR_ITERATIONS;
#endif
#ifdef _SC_THREAD_KEYS_MAX
  case 0x004b:
    return _SC_THREAD_KEYS_MAX;
#endif
#ifdef _SC_THREAD_STACK_MIN
  case 0x004c:
    return _SC_THREAD_STACK_MIN;
#endif
#ifdef _SC_THREAD_THREADS_MAX
  case 0x004d:
    return _SC_THREAD_THREADS_MAX;
#endif
#ifdef _SC_TTY_NAME_MAX
  case 0x004e:
    return _SC_TTY_NAME_MAX;
#endif
#ifdef _SC_THREADS
  case 0x004f:
    return _SC_THREADS;
#endif
#ifdef _SC_THREAD_ATTR_STACKADDR
  case 0x0050:
    return _SC_THREAD_ATTR_STACKADDR;
#endif
#ifdef _SC_THREAD_ATTR_STACKSIZE
  case 0x0051:
    return _SC_THREAD_ATTR_STACKSIZE;
#endif
#ifdef _SC_THREAD_PRIORITY_SCHEDULING
  case 0x0052:
    return _SC_THREAD_PRIORITY_SCHEDULING;
#endif
#ifdef _SC_THREAD_PRIO_INHERIT
  case 0x0053:
    return _SC_THREAD_PRIO_INHERIT;
#endif
#ifdef _SC_THREAD_PRIO_PROTECT
  case 0x0054:
    return _SC_THREAD_PRIO_PROTECT;
#endif
#ifdef _SC_THREAD_SAFE_FUNCTIONS
  case 0x0055:
    return _SC_THREAD_SAFE_FUNCTIONS;
#endif
#ifdef _SC_NPROCESSORS_CONF
  case 0x0060:
    return _SC_NPROCESSORS_CONF;
#endif
#ifdef _SC_NPROCESSORS_ONLN
  case 0x0061:
    return _SC_NPROCESSORS_ONLN;
#endif
#ifdef _SC_PHYS_PAGES
  case 0x0062:
    return _SC_PHYS_PAGES;
#endif
#ifdef _SC_AVPHYS_PAGES
  case 0x0063:
    return _SC_AVPHYS_PAGES;
#endif
#ifdef _SC_MONOTONIC_CLOCK
  case 0x0064:
    return _SC_MONOTONIC_CLOCK;
#endif
#ifdef _SC_2_PBS
  case 0x0065:
    return _SC_2_PBS;
#endif
#ifdef _SC_2_PBS_ACCOUNTING
  case 0x0066:
    return _SC_2_PBS_ACCOUNTING;
#endif
#ifdef _SC_2_PBS_CHECKPOINT
  case 0x0067:
    return _SC_2_PBS_CHECKPOINT;
#endif
#ifdef _SC_2_PBS_LOCATE
  case 0x0068:
    return _SC_2_PBS_LOCATE;
#endif
#ifdef _SC_2_PBS_MESSAGE
  case 0x0069:
    return _SC_2_PBS_MESSAGE;
#endif
#ifdef _SC_2_PBS_TRACK
  case 0x006a:
    return _SC_2_PBS_TRACK;
#endif
#ifdef _SC_ADVISORY_INFO
  case 0x006b:
    return _SC_ADVISORY_INFO;
#endif
#ifdef _SC_BARRIERS
  case 0x006c:
    return _SC_BARRIERS;
#endif
#ifdef _SC_CLOCK_SELECTION
  case 0x006d:
    return _SC_CLOCK_SELECTION;
#endif
#ifdef _SC_CPUTIME
  case 0x006e:
    return _SC_CPUTIME;
#endif
#ifdef _SC_HOST_NAME_MAX
  case 0x006f:
    return _SC_HOST_NAME_MAX;
#endif
#ifdef _SC_IPV6
  case 0x0070:
    return _SC_IPV6;
#endif
#ifdef _SC_RAW_SOCKETS
  case 0x0071:
    return _SC_RAW_SOCKETS;
#endif
#ifdef _SC_READER_WRITER_LOCKS
  case 0x0072:
    return _SC_READER_WRITER_LOCKS;
#endif
#ifdef _SC_REGEXP
  case 0x0073:
    return _SC_REGEXP;
#endif
#ifdef _SC_SHELL
  case 0x0074:
    return _SC_SHELL;
#endif
#ifdef _SC_SPAWN
  case 0x0075:
    return _SC_SPAWN;
#endif
#ifdef _SC_SPIN_LOCKS
  case 0x0076:
    return _SC_SPIN_LOCKS;
#endif
#ifdef _SC_SPORADIC_SERVER
  case 0x0077:
    return _SC_SPORADIC_SERVER;
#endif
#ifdef _SC_SS_REPL_MAX
  case 0x0078:
    return _SC_SS_REPL_MAX;
#endif
#ifdef _SC_SYMLOOP_MAX
  case 0x0079:
    return _SC_SYMLOOP_MAX;
#endif
#ifdef _SC_THREAD_CPUTIME
  case 0x007a:
    return _SC_THREAD_CPUTIME;
#endif
#ifdef _SC_THREAD_PROCESS_SHARED
  case 0x007b:
    return _SC_THREAD_PROCESS_SHARED;
#endif
#ifdef _SC_THREAD_ROBUST_PRIO_INHERIT
  case 0x007c:
    return _SC_THREAD_ROBUST_PRIO_INHERIT;
#endif
#ifdef _SC_THREAD_ROBUST_PRIO_PROTECT
  case 0x007d:
    return _SC_THREAD_ROBUST_PRIO_PROTECT;
#endif
#ifdef _SC_THREAD_SPORADIC_SERVER
  case 0x007e:
    return _SC_THREAD_SPORADIC_SERVER;
#endif
#ifdef _SC_TIMEOUTS
  case 0x007f:
    return _SC_TIMEOUTS;
#endif
#ifdef _SC_TRACE
  case 0x0080:
    return _SC_TRACE;
#endif
#ifdef _SC_TRACE_EVENT_FILTER
  case 0x0081:
    return _SC_TRACE_EVENT_FILTER;
#endif
#ifdef _SC_TRACE_EVENT_NAME_MAX
  case 0x0082:
    return _SC_TRACE_EVENT_NAME_MAX;
#endif
#ifdef _SC_TRACE_INHERIT
  case 0x0083:
    return _SC_TRACE_INHERIT;
#endif
#ifdef _SC_TRACE_LOG
  case 0x0084:
    return _SC_TRACE_LOG;
#endif
#ifdef _SC_TRACE_NAME_MAX
  case 0x0085:
    return _SC_TRACE_NAME_MAX;
#endif
#ifdef _SC_TRACE_SYS_MAX
  case 0x0086:
    return _SC_TRACE_SYS_MAX;
#endif
#ifdef _SC_TRACE_USER_EVENT_MAX
  case 0x0087:
    return _SC_TRACE_USER_EVENT_MAX;
#endif
#ifdef _SC_TYPED_MEMORY_OBJECTS
  case 0x0088:
    return _SC_TYPED_MEMORY_OBJECTS;
#endif
#ifdef _SC_V7_ILP32_OFF32
  case 0x0089:
    return _SC_V7_ILP32_OFF32;
#endif
#ifdef _SC_V7_ILP32_OFFBIG
  case 0x008a:
    return _SC_V7_ILP32_OFFBIG;
#endif
#ifdef _SC_V7_LP64_OFF64
  case 0x008b:
    return _SC_V7_LP64_OFF64;
#endif
#ifdef _SC_V7_LPBIG_OFFBIG
  case 0x008c:
    return _SC_V7_LPBIG_OFFBIG;
#endif
#ifdef _SC_XOPEN_STREAMS
  case 0x008d:
    return _SC_XOPEN_STREAMS;
#endif
#ifdef _SC_XOPEN_UUCP
  case 0x008e:
    return _SC_XOPEN_UUCP;
#endif
#ifdef _SC_LEVEL1_ICACHE_SIZE
  case 0x008f:
    return _SC_LEVEL1_ICACHE_SIZE;
#endif
#ifdef _SC_LEVEL1_ICACHE_ASSOC
  case 0x0090:
    return _SC_LEVEL1_ICACHE_ASSOC;
#endif
#ifdef _SC_LEVEL1_ICACHE_LINESIZE
  case 0x0091:
    return _SC_LEVEL1_ICACHE_LINESIZE;
#endif
#ifdef _SC_LEVEL1_DCACHE_SIZE
  case 0x0092:
    return _SC_LEVEL1_DCACHE_SIZE;
#endif
#ifdef _SC_LEVEL1_DCACHE_ASSOC
  case 0x0093:
    return _SC_LEVEL1_DCACHE_ASSOC;
#endif
#ifdef _SC_LEVEL1_DCACHE_LINESIZE
  case 0x0094:
    return _SC_LEVEL1_DCACHE_LINESIZE;
#endif
#ifdef _SC_LEVEL2_CACHE_SIZE
  case 0x0095:
    return _SC_LEVEL2_CACHE_SIZE;
#endif
#ifdef _SC_LEVEL2_CACHE_ASSOC
  case 0x0096:
    return _SC_LEVEL2_CACHE_ASSOC;
#endif
#ifdef _SC_LEVEL2_CACHE_LINESIZE
  case 0x0097:
    return _SC_LEVEL2_CACHE_LINESIZE;
#endif
#ifdef _SC_LEVEL3_CACHE_SIZE
  case 0x0098:
    return _SC_LEVEL3_CACHE_SIZE;
#endif
#ifdef _SC_LEVEL3_CACHE_ASSOC
  case 0x0099:
    return _SC_LEVEL3_CACHE_ASSOC;
#endif
#ifdef _SC_LEVEL3_CACHE_LINESIZE
  case 0x009a:
    return _SC_LEVEL3_CACHE_LINESIZE;
#endif
#ifdef _SC_LEVEL4_CACHE_SIZE
  case 0x009b:
    return _SC_LEVEL4_CACHE_SIZE;
#endif
#ifdef _SC_LEVEL4_CACHE_ASSOC
  case 0x009c:
    return _SC_LEVEL4_CACHE_ASSOC;
#endif
#ifdef _SC_LEVEL4_CACHE_LINESIZE
  case 0x009d:
    return _SC_LEVEL4_CACHE_LINESIZE;
#endif
  default:
    fprintf(stderr, "sysconf constant (%d) is not mapped\n", name);
    abort();
  }
  return 0xFFFF;
}

long
bionic_sysconf(int name)
{
  verbose("0x%x", name);
  return sysconf(bionic_sysconf_to_glibc_sysconf(name));
}

static void
__libc_fini(int signal, void *array)
{
  void** fini_array = (void**)array;

  if (!array || (size_t)fini_array[0] != (size_t)~0)
    return;

  fini_array += 1;

  int count;
  for (count = 0; fini_array[count]; ++count);

  for (; count > 0; --count) {
    const union {
      void *ptr;
      void (*fun)(void);
    } fini = { .ptr = fini_array[count] };

    if ((size_t)fini.ptr != (size_t)~0)
      fini.fun();
  }
}

struct bionic_structors {
  void (**preinit_array)(void);
  void (**init_array)(void);
  void (**fini_array)(void);
};

__attribute__((noreturn)) void
bionic___libc_init(void *raw_args, void (*onexit)(void), int (*slingshot)(int, char**, char**), struct bionic_structors const *const structors)
{
  // linker has already called the constructors

  union {
    struct s {
      uintptr_t argc;
      char **argv;
    } s;
    char bytes[sizeof(struct s)];
  } arg;

  memcpy(arg.bytes, raw_args, sizeof(arg.bytes));

  if (structors->fini_array && on_exit(__libc_fini, structors->fini_array)) {
    fprintf(stderr, "__cxa_atexit failed\n");
    abort();
  }

  exit(slingshot(arg.s.argc, arg.s.argv, arg.s.argv + arg.s.argc + 1));
}

#ifdef VERBOSE_FUNCTIONS
/* ---- Verbose libc tracing ---- */
#include <stdarg.h>
#include <string.h>

/**
 * This file implements functions only for verbose output, which is useful for debugging.
 * These functions can be enabled with -DVERBOSE_FUNCTIONS
 */

char*
bionic_realpath(const char *path, char *resolved_path)
{
  verbose("%s", path);
  return realpath(path, resolved_path);
}

int
bionic_chdir(const char *path)
{
  verbose("%s", path);
  return chdir(path);
}

int
bionic_rename(const char *old, const char *fresh)
{
  verbose("%s -> %s", old, fresh);
  return rename(old, fresh);
}

int
bionic_access(const char *path, int amode)
{
  verbose("%s (%d)", path, amode);
  return access(path, amode);
}

FILE*
bionic_fopen(const char *path,  const char *mode)
{
  verbose("%s %s", path, mode);
  return fopen(path, mode);
}

int
bionic_mkdir(const char *path, mode_t mode)
{
  verbose("%s -> %u", path, mode);
  return mkdir(path, mode);
}

DIR*
bionic_opendir(const char *path)
{
  verbose("%s", path);
  return opendir(path);
}

int
bionic_sprintf(char *str, const char *fmt, ...)
{
  va_list ap;
  va_start(ap, fmt);
  int r = vsprintf(str, fmt, ap);
  va_end(ap);
  verbose("%s == %s", fmt, str);
  return r;
}

int
bionic_snprintf(char *str, size_t size, const char *fmt, ...)
{
  va_list ap;
  va_start(ap, fmt);
  int r = vsnprintf(str, size, fmt, ap);
  va_end(ap);
  verbose("%s (%zu) == %s", fmt, size, str);
  return r;
}

size_t
bionic_strlen(const char *str)
{
  verbose("%s (%zu)", str, strlen(str));
  return strlen(str);
}

char*
bionic_strchr(const char *str, int c)
{
  verbose("%s %c", str, c);
  return strchr(str, c);
}

char*
bionic_strcpy(char *dest, const char *src)
{
  verbose("%s", src);
  return strcpy(dest, src);
}

char*
bionic_strncpy(char *dest, const char *src, size_t n)
{
  verbose("%s (%zu)", src, n);
  return strncpy(dest, src, n);
}

extern char* strdup(const char*);

char*
bionic_strdup(const char *str)
{
  verbose("%s", str);
  return strdup(str);
}

char*
bionic_strstr(const char *haystack, const char *needle)
{
  verbose("%s, %s", haystack, needle);
  return strstr(haystack, needle);
}

int
bionic_strcmp(const char *s1, const char *s2)
{
  verbose("%s == %s", s1, s2);
  return strcmp(s1, s2);
}

int
bionic_strncmp(const char *s1, const char *s2, size_t n)
{
  verbose("%s == %s (%zu)", s1, s2, n);
  return strncmp(s1, s2, n);
}

ssize_t
bionic_readlink(const char *path, char *buf, size_t bufsize)
{
  verbose("%s", path);
  return readlink(path, buf, bufsize);
}

int
bionic_unlink(const char *path)
{
  verbose("%s", path);
  return unlink(path);
}

char*
bionic_getenv(const char *name)
{
  verbose("%s", name);
  return getenv(name);
}
#endif

/* ---- stdio (bionic pre-M standard stream compatibility) ---- */

struct bionic___sFILE {
#if defined(__LP64__)
  char _pad[152];
#else
  char _pad[84];
#endif
} __attribute__((aligned(sizeof(void*))));

// Bionic standard stream support pre-M Android
// Post-M it's saner and they point to stdin/stdout/stderr symbols instead
const struct bionic___sFILE bionic___sF[3] = {
  {{ 's', 't', 'd', 'i', 'n' }},
  {{ 's', 't', 'd', 'o', 'u', 't' }},
  {{ 's', 't', 'd', 'e', 'r', 'r' }}
};

static inline FILE*
bionic_file_to_glibc_file(FILE *f)
{
  if (f == (void*)&bionic___sF[0])
    return stdin;
  else if (f == (void*)&bionic___sF[1])
    return stdout;
  else if (f == (void*)&bionic___sF[2])
    return stderr;
  return f;
}

// libstdc++ uses these directly for standard streams, thus we need to wrap em
// and IO_file wraps aren't enough.

int
bionic_fflush(FILE *f)
{
  return fflush(bionic_file_to_glibc_file(f));
}

size_t
bionic_fwrite(const void *ptr, size_t size, size_t nmemb, FILE *stream)
{
  return fwrite(ptr, size, nmemb, bionic_file_to_glibc_file(stream));
}

int
bionic_putc(int ch, FILE *f)
{
  return putc(ch, bionic_file_to_glibc_file(f));
}

// Wrapping internal glibc VTABLE functions to handle bionic's pre-M crap
// We define __real_IO_file_xsputn above so linker will link our library.

size_t
__wrap_IO_file_xsputn(FILE *f, const void *buf, size_t n)
{
  return __real_IO_file_xsputn(bionic_file_to_glibc_file(f), buf, n);
}

/* ---- SHA-1 (Public Domain, Steve Reid <steve@edmweb.com>) ---- */

typedef struct
{
  uint32_t state[5];
  uint32_t count[2];
  unsigned char buffer[64];
} SHA1_CTX;

#define SHA1HANDSOFF

#define rol(value, bits) (((value) << (bits)) | ((value) >> (32 - (bits))))

#if BYTE_ORDER == LITTLE_ENDIAN
#define blk0(i) (block->l[i] = (rol(block->l[i],24)&0xFF00FF00) \
    |(rol(block->l[i],8)&0x00FF00FF))
#elif BYTE_ORDER == BIG_ENDIAN
#define blk0(i) block->l[i]
#else
#error "Endianness not defined!"
#endif
#define blk(i) (block->l[i&15] = rol(block->l[(i+13)&15]^block->l[(i+8)&15] \
    ^block->l[(i+2)&15]^block->l[i&15],1))

#define R0(v,w,x,y,z,i) z+=((w&(x^y))^y)+blk0(i)+0x5A827999+rol(v,5);w=rol(w,30);
#define R1(v,w,x,y,z,i) z+=((w&(x^y))^y)+blk(i)+0x5A827999+rol(v,5);w=rol(w,30);
#define R2(v,w,x,y,z,i) z+=(w^x^y)+blk(i)+0x6ED9EBA1+rol(v,5);w=rol(w,30);
#define R3(v,w,x,y,z,i) z+=(((w|x)&y)|(w&x))+blk(i)+0x8F1BBCDC+rol(v,5);w=rol(w,30);
#define R4(v,w,x,y,z,i) z+=(w^x^y)+blk(i)+0xCA62C1D6+rol(v,5);w=rol(w,30);

void SHA1Transform(
  uint32_t state[5],
  const unsigned char buffer[64]
)
{
  uint32_t a, b, c, d, e;

  typedef union
  {
    unsigned char c[64];
    uint32_t l[16];
  } CHAR64LONG16;

#ifdef SHA1HANDSOFF
  CHAR64LONG16 block[1];
  memcpy(block, buffer, 64);
#else
  CHAR64LONG16 *block = (const CHAR64LONG16 *) buffer;
#endif
  a = state[0];
  b = state[1];
  c = state[2];
  d = state[3];
  e = state[4];
  R0(a,b,c,d,e, 0);
  R0(e,a,b,c,d, 1);
  R0(d,e,a,b,c, 2);
  R0(c,d,e,a,b, 3);
  R0(b,c,d,e,a, 4);
  R0(a,b,c,d,e, 5);
  R0(e,a,b,c,d, 6);
  R0(d,e,a,b,c, 7);
  R0(c,d,e,a,b, 8);
  R0(b,c,d,e,a, 9);
  R0(a,b,c,d,e,10);
  R0(e,a,b,c,d,11);
  R0(d,e,a,b,c,12);
  R0(c,d,e,a,b,13);
  R0(b,c,d,e,a,14);
  R0(a,b,c,d,e,15);
  R1(e,a,b,c,d,16);
  R1(d,e,a,b,c,17);
  R1(c,d,e,a,b,18);
  R1(b,c,d,e,a,19);
  R2(a,b,c,d,e,20);
  R2(e,a,b,c,d,21);
  R2(d,e,a,b,c,22);
  R2(c,d,e,a,b,23);
  R2(b,c,d,e,a,24);
  R2(a,b,c,d,e,25);
  R2(e,a,b,c,d,26);
  R2(d,e,a,b,c,27);
  R2(c,d,e,a,b,28);
  R2(b,c,d,e,a,29);
  R2(a,b,c,d,e,30);
  R2(e,a,b,c,d,31);
  R2(d,e,a,b,c,32);
  R2(c,d,e,a,b,33);
  R2(b,c,d,e,a,34);
  R2(a,b,c,d,e,35);
  R2(e,a,b,c,d,36);
  R2(d,e,a,b,c,37);
  R2(c,d,e,a,b,38);
  R2(b,c,d,e,a,39);
  R3(a,b,c,d,e,40);
  R3(e,a,b,c,d,41);
  R3(d,e,a,b,c,42);
  R3(c,d,e,a,b,43);
  R3(b,c,d,e,a,44);
  R3(a,b,c,d,e,45);
  R3(e,a,b,c,d,46);
  R3(d,e,a,b,c,47);
  R3(c,d,e,a,b,48);
  R3(b,c,d,e,a,49);
  R3(a,b,c,d,e,50);
  R3(e,a,b,c,d,51);
  R3(d,e,a,b,c,52);
  R3(c,d,e,a,b,53);
  R3(b,c,d,e,a,54);
  R3(a,b,c,d,e,55);
  R3(e,a,b,c,d,56);
  R3(d,e,a,b,c,57);
  R3(c,d,e,a,b,58);
  R3(b,c,d,e,a,59);
  R4(a,b,c,d,e,60);
  R4(e,a,b,c,d,61);
  R4(d,e,a,b,c,62);
  R4(c,d,e,a,b,63);
  R4(b,c,d,e,a,64);
  R4(a,b,c,d,e,65);
  R4(e,a,b,c,d,66);
  R4(d,e,a,b,c,67);
  R4(c,d,e,a,b,68);
  R4(b,c,d,e,a,69);
  R4(a,b,c,d,e,70);
  R4(e,a,b,c,d,71);
  R4(d,e,a,b,c,72);
  R4(c,d,e,a,b,73);
  R4(b,c,d,e,a,74);
  R4(a,b,c,d,e,75);
  R4(e,a,b,c,d,76);
  R4(d,e,a,b,c,77);
  R4(c,d,e,a,b,78);
  R4(b,c,d,e,a,79);
  state[0] += a;
  state[1] += b;
  state[2] += c;
  state[3] += d;
  state[4] += e;
  a = b = c = d = e = 0;
#ifdef SHA1HANDSOFF
  memset(block, '\0', sizeof(block));
#endif
}

void SHA1Init(SHA1_CTX *context)
{
  context->state[0] = 0x67452301;
  context->state[1] = 0xEFCDAB89;
  context->state[2] = 0x98BADCFE;
  context->state[3] = 0x10325476;
  context->state[4] = 0xC3D2E1F0;
  context->count[0] = context->count[1] = 0;
}

void SHA1Update(SHA1_CTX *context, const unsigned char *data, uint32_t len)
{
  uint32_t i, j;

  j = context->count[0];
  if ((context->count[0] += len << 3) < j)
    context->count[1]++;
  context->count[1] += (len >> 29);
  j = (j >> 3) & 63;
  if ((j + len) > 63) {
    memcpy(&context->buffer[j], data, (i = 64 - j));
    SHA1Transform(context->state, context->buffer);
    for (; i + 63 < len; i += 64)
      SHA1Transform(context->state, &data[i]);
    j = 0;
  } else {
    i = 0;
  }
  memcpy(&context->buffer[j], &data[i], len - i);
}

void SHA1Final(unsigned char digest[20], SHA1_CTX *context)
{
  unsigned i;
  unsigned char finalcount[8];
  unsigned char c;

  for (i = 0; i < 8; i++)
    finalcount[i] = (unsigned char)((context->count[(i >= 4 ? 0 : 1)] >> ((3 - (i & 3)) * 8)) & 255);
  c = 0200;
  SHA1Update(context, &c, 1);
  while ((context->count[0] & 504) != 448) {
    c = 0000;
    SHA1Update(context, &c, 1);
  }
  SHA1Update(context, finalcount, 8);
  for (i = 0; i < 20; i++)
    digest[i] = (unsigned char)((context->state[i >> 2] >> ((3 - (i & 3)) * 8)) & 255);
  memset(context, '\0', sizeof(*context));
  memset(&finalcount, '\0', sizeof(finalcount));
}

void SHA1(char *hash_out, const char *str, int len)
{
  SHA1_CTX ctx;
  int ii;

  SHA1Init(&ctx);
  for (ii = 0; ii < len; ii += 1)
    SHA1Update(&ctx, (const unsigned char*)str + ii, 1);
  SHA1Final((unsigned char*)hash_out, &ctx);
  hash_out[20] = '\0';
}

/* ---- BSD compat (getprogname / setprogname) ---- */

extern const char *__progname;

static char*
strrchr_safe(const char *s, int c)
{
  char *r = (char*)strrchr(s, c);
  return (r ? r : (char*)s);
}

const char*
bionic_getprogname(void)
{
  return __progname;
}

void
bionic_setprogname(const char *progname)
{
  __progname = strrchr_safe(progname, '/') + 1;
}

/* ---- anti-anti-debug (hide TracerPid from /proc/self/status) ---- */

int
bionic_open(const char *path, int oflag, ...)
{
  if (!strcmp(path, "/proc/self/status")) {
    static FILE *faked = NULL;

    if (!faked) {
      static char status[4096];

      {
        FILE *f = fopen(path, "rb");
        assert(f && "/proc/self/status failed to open :/");
        const size_t ret = fread(status, 1, sizeof(status), f);
        assert(ret <= sizeof(status) && "/proc/self/status doesn't fit in 4096 bytes :/");
        fclose(f);
      }

      for (char *s, *e; (s = strstr(status, "TracerPid:\t"));) {
        for (e = s; (size_t)(e - status) < sizeof(status) && *e && *e != '\n'; ++e);
        memmove(s, e, sizeof(status) - (e - status));
        break;
      }

      faked = fmemopen(status, sizeof(status), "rb");
      assert(faked && "fmemopen failed :/");
    }

    return fileno(faked);
  }

  return open(path, oflag);
}

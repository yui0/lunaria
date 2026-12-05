/* Shim for building Apple migcom on Linux: stand-ins for Darwin-only macros. */
#include <stdint.h>
#include <sys/types.h>
#include <stddef.h>
/* The SDK's Mach headers pick their machine layer from __i386__/__x86_64__ or
 * __arm__/__arm64__ and reject anything else (Linux aarch64 only defines
 * __aarch64__).  migcom only needs the 64-bit LP64 types, which are identical
 * on both, so present an x86_64 host to them.  libc headers must be read first:
 * once they are include-guarded the fake macro cannot reach them. */
#if defined(__aarch64__) && !defined(__x86_64__)
#include <assert.h>
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>
#include <unistd.h>
#include <sys/stat.h>
#include <sys/wait.h>
#define __x86_64__ 1
#endif
/* SDK headers call __has_feature in #if expressions, even on older GCC. */
#ifndef __has_feature
#define __has_feature(x) 0
#endif
#define __kernel_ptr_semantics
#define __DARWIN_ALIGN32(x)
#define __DARWIN_ALIGN(x)
#define __AVAILABILITY_INTERNAL__
#ifndef __APPLE__
#define __APPLE__ 1
#endif
#define __MACH__ 1
typedef unsigned int __darwin_natural_t;
#define __enum_decl(name, type, ...) typedef type name; enum __VA_ARGS__
#define __options_decl(name, type, ...) typedef type name; enum __VA_ARGS__
#define __enum_closed

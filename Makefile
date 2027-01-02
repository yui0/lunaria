# Copyright © 2026 Yuichiro Nakada / Project Lunaria
#
# This Source Code Form is subject to the terms of the Mozilla Public
# License, v. 2.0. If a copy of the MPL was not distributed with this
# file, You can obtain one at https://mozilla.org/MPL/2.0/.
#
# ---------------------------------------------------------------------------
# Contents:
#   1.  Variables and flags — compiler settings, guest ABI test commands
#       (ABI*_CC) and the GUEST_ABI_TEST macro that folds 32/64 test pairs
#   2.  Host platform detection and libraries (macOS / Linux / Windows)
#   3.  Guest platform libraries — syslib (real bionic arm64 libm/libc/libz),
#       guestlib, artlib
#   4.  Cross toolchain convenience targets (x86, x86_64, armeabi, ...)
#   5.  Guest runtime libraries (libdl, libpthread, libc, libjvm, ...)
#   6.  Host objects, the lunaria link, install / clean / luna-browser
#   7.  Dalvik bytecode emulator and its guest ABI tests
#   8.  dynarmic A32 JIT sub-build
#   9.  Guest and host tests (keymap, sched, host-*, unicode, GMS, ...)
#  10.  Fetch targets (test APKs and openh264)
#  11.  Packaging and distribution (dist, dist-cross-win, dist-mac)
# ---------------------------------------------------------------------------

PREFIX ?= /usr/local
BINDIR ?= /bin
LIBDIR ?= /lib
RUNTIMEDIR ?= /lunaria

# The guest tests run lunaria without opening a window.  A test that needs one
# sets LUNARIA_PBUFFER=0 itself; `make LUNARIA_PBUFFER=0 <test>` shows any other.
export LUNARIA_PBUFFER ?= 1

.DEFAULT_GOAL := all
.SUFFIXES:

RM = rm -f

WARNINGS = -Wall -Wextra -Wpedantic -Wformat=2 -Wstrict-aliasing=3 -Wno-strict-overflow -Wno-stack-usage \
	-Wno-float-equal -Wno-format-nonliteral -Wcast-align -Wpointer-arith -Wchar-subscripts -Warray-bounds=2 -Wno-unused-parameter \
	-Wno-stringop-overflow -Wno-maybe-uninitialized -Wno-override-init -Wno-unused-function -Wno-unused-const-variable \
	-Wno-unused-variable -Wno-unused-but-set-variable -Wno-unused-result -Wno-sign-compare -Wno-type-limits \
	-Wno-format-truncation -Wno-array-bounds -Wno-comment

# clang rejects GCC-only options such as -Warray-bounds=2, and its -Wcast-align
# also flags byte-buffer casts that are harmless on x86-64 and arm64.
CC_IS_CLANG := $(findstring clang,$(shell $(CC) --version 2>/dev/null))
ifneq ($(CC_IS_CLANG),)
WARNINGS += -Wno-unknown-warning-option -Wno-cast-align
endif

OPTFLAGS ?= -g -O2
CFLAGS ?= $(OPTFLAGS) $(WARNINGS)
CFLAGS += -std=c11
LDFLAGS += $(OPT_LDFLAGS)
CPPFLAGS ?= -D_FORTIFY_SOURCE=2
CPPFLAGS += -Isrc -DANDROID_X86_LINKER # -DVERBOSE_FUNCTIONS
# Optional host instrumentation for reproducing intermittent emulator memory
# faults: `make -B SANITIZE=-fsanitize=address lunaria`.
SANITIZE ?=
# Default: x86 (32-bit). Use targets below for other ABIs.

# Flags for the guest ABI tests: freestanding ARM objects linked against
# nothing.  -ffreestanding -nostdlibinc: there is no target sysroot here, so
# jni.h's <stdint.h> / <stdarg.h> have to come from clang's own resource
# directory.
ABI_TEST_CFLAGS = -fPIC -shared -nostdlib -nostdlibinc -ffreestanding -O1 \
	-fuse-ld=lld -Isrc -Itest -Wall -Wextra -Wno-unused-parameter \
	-Wl,--unresolved-symbols=ignore-all

# Cross-compile commands for the guest ABI tests.  Every test links the same
# way; only the target triple differs, and the 32-bit one has a few flavours:
#
#   ABI32_CC         armv7-a, soft-float ABI with VFPv3 — the standard guest ABI
#   ABI32_BASE_CC    armv7-a, no float flags (settings/classloader/proc/heap)
#   ABI32_HF_CC      armv7-a hard-float triple with -mfloat-abi=softfp
#   ABI32_HFBARE_CC  armv7-a hard-float triple, no float-abi flag (aeabi/dac)
#   ABI32_ARM_CC     armv7 (JNI fixture tests)
#   ABI64_CC         aarch64 — the only 64-bit flavour
#   *_ANDROID_CC     the android21 triples used by the mmap ABI test
ABI32_CC          = clang -target armv7a-linux-gnueabi -mfloat-abi=softfp -mfpu=vfpv3 $(ABI_TEST_CFLAGS)
ABI32_BASE_CC     = clang -target armv7a-linux-gnueabi $(ABI_TEST_CFLAGS)
ABI32_HF_CC       = clang -target armv7a-linux-gnueabihf -mfloat-abi=softfp $(ABI_TEST_CFLAGS)
ABI32_HFBARE_CC   = clang -target armv7a-linux-gnueabihf $(ABI_TEST_CFLAGS)
ABI32_ARM_CC      = clang -target armv7-linux-gnueabi $(ABI_TEST_CFLAGS)
ABI32_ANDROID_CC  = clang -target armv7a-linux-androideabi21 -mfloat-abi=softfp -mfpu=vfpv3 $(ABI_TEST_CFLAGS)
ABI64_CC          = clang -target aarch64-linux-gnu $(ABI_TEST_CFLAGS)
ABI64_ANDROID_CC  = clang -target aarch64-linux-android21 $(ABI_TEST_CFLAGS)

# A guest ABI test pair: cross-compile one test source for both guest ABIs.
#   $(1) output stem   -> $(BUILD_DIR)/$(1)32.so and $(1)64.so
#   $(2) prerequisites — the test source plus anything else it needs
#   $(3) 32-bit compile command (one of the ABI32_*_CC variables above)
#   $(4) extra compiler flags, applied to both ABIs (often empty)
#   $(5) 64-bit compile command (defaults to $(ABI64_CC))
define GUEST_ABI_TEST
$(BUILD_DIR)/$(1)32.so: $(2) | $(BUILD_DIR)
	$(3)$(if $(4), $(4)) -o $$@ $$<
$(BUILD_DIR)/$(1)64.so: $(2) | $(BUILD_DIR)
	$(if $(5),$(5),$(ABI64_CC))$(if $(4), $(4)) -o $$@ $$<
endef

# The host operating system, one file per platform.  A build compiles exactly
# one of them, so each is free to include whatever its own platform needs and
# none of them carries an #ifdef for the other two.  See src/lunaria_os.h.
LUNA_OS_NAME := $(shell uname -s)
ifeq ($(LUNA_OS_NAME),Darwin)
LUNA_OS_SRC = src/lunaria_mac.c
else ifneq (,$(findstring MINGW,$(LUNA_OS_NAME)))
LUNA_OS_SRC = src/lunaria_windows.c
else ifneq (,$(findstring MSYS,$(LUNA_OS_NAME)))
LUNA_OS_SRC = src/lunaria_windows.c
else ifneq (,$(findstring CYGWIN,$(LUNA_OS_NAME)))
LUNA_OS_SRC = src/lunaria_windows.c
else
LUNA_OS_SRC = src/lunaria_linux.c
endif
# Intermediate objects and scratch space live outside the source tree.
BUILD_DIR ?= /tmp/lunaria-build
LUNA_OS_OBJ = $(BUILD_DIR)/lunaria_os.o $(BUILD_DIR)/lunaria_file.o

# TLS and X.509: Mbed TLS (Apache-2.0, vendored in src/thirdparty/mbedtls) behind
# luna_ossl, a small layer that keeps the OpenSSL-shaped calls the runtime was
# written against.  Nothing here needs, bundles or links OpenSSL.
LUNA_TLS_DIR    = src/thirdparty
LUNA_TLS_CSRC   = $(wildcard $(LUNA_TLS_DIR)/mbedtls/library/*.c) $(wildcard $(LUNA_TLS_DIR)/luna_ossl/lo_*.c)
LUNA_TLS_OBJ    = $(patsubst $(LUNA_TLS_DIR)/%.c,$(BUILD_DIR)/tls/%.o,$(LUNA_TLS_CSRC))
LUNA_TLS_LIB    = $(BUILD_DIR)/libluna_tls.a
LUNA_TLS_INC    = -I$(LUNA_TLS_DIR)/luna_ossl
LUNA_TLS_HDR    = $(wildcard $(LUNA_TLS_DIR)/luna_ossl/*.h $(LUNA_TLS_DIR)/luna_ossl/openssl/*.h) $(LUNA_TLS_DIR)/mbedtls/include/mbedtls/mbedtls_config.h
LUNA_TLS_CFLAGS = -std=gnu11 -O2 -fPIC -ffunction-sections -fdata-sections -w \
	-I$(LUNA_TLS_DIR)/mbedtls/include -I$(LUNA_TLS_DIR)/mbedtls/library -I$(LUNA_TLS_DIR)/luna_ossl

# The dynarmic sub-build's driver.  Only the macOS branch below used to set
# this, so `make dynarmic-build` on a Linux host ran an empty command and
# reported the archive as up to date without ever producing it.
CMAKE ?= cmake
DYNARMIC_JOBS ?= $(shell getconf _NPROCESSORS_ONLN 2>/dev/null || echo 1)

LIBC_SRC = src/lib/libc.c
LIBC_CPPFLAGS =
HOST_LINK_ALIASES = libdl.so libpthread.so
HOST_JVM_LIB = runtime/libjvm.so

# Host graphics and system libraries.  The macOS build uses GLFW's Cocoa
# backend and ANGLE's Metal backend from .deps/; no X11 or Linux libEGL is
# involved.  `make macos-deps` produces these files without Homebrew.
ifeq ($(LUNA_OS_NAME),Darwin)
MAC_DEPS          = .deps
MAC_SDK           = $(shell xcrun --show-sdk-path)
CMAKE             = $(MAC_DEPS)/bin/cmake
# Without this a binary is marked as needing the macOS it was built on (a
# 27.0 executable refuses to start on 26), however little it uses of it.  The
# compiler and linker both read the variable.
MAC_MIN_VERSION  ?= 13.0
export MACOSX_DEPLOYMENT_TARGET = $(MAC_MIN_VERSION)
DYNARMIC_CMAKE_FLAGS = -DBOOST_ROOT=$(abspath $(MAC_DEPS)/boost) \
	-DBoost_NO_SYSTEM_PATHS=ON -DCMAKE_CXX_FLAGS=-DFMT_CONSTEVAL= \
	-DCMAKE_OSX_DEPLOYMENT_TARGET=$(MAC_MIN_VERSION)
HOST_CPPFLAGS     = -DEGL_NO_PLATFORM_SPECIFIC_TYPES -I$(MAC_DEPS)/boost \
	-I$(MAC_DEPS)/linux-abi -I$(MAC_DEPS)/khronos/include \
	-I$(MAC_DEPS)/vulkan/include \
	-I$(MAC_DEPS)/glfw/include \
	-I$(MAC_DEPS)/moltenvk/include
HOST_GL_LIBS      = $(MAC_DEPS)/lib/libEGL.dylib $(MAC_DEPS)/lib/libGLESv2.dylib
HOST_Z_LIBS       = $(MAC_SDK)/usr/lib/libz.tbd
HOST_WINDOW_LIBS  = $(MAC_DEPS)/lib/libglfw3.a -framework Cocoa \
	-framework IOKit -framework CoreFoundation -framework QuartzCore \
	-framework AudioToolbox
HOST_CRYPTO_LIBS  = $(LUNA_TLS_LIB)
HOST_CHARSET_LIBS     = -liconv
HOST_DL_LIBS      = runtime/libdl.so
HOST_SYSTEM_DL_LIBS =
HOST_RT_LIBS      =
HOST_LIBC_LIBS    =
HOST_LIBC_LDFLAGS =
# bundle-macos.sh rewrites install names and rpaths when it builds the .app;
# that needs room in the load commands, which has to be asked for at link time.
HOST_SO_LDFLAGS   = -Wl,-undefined,dynamic_lookup \
	-Wl,-headerpad_max_install_names \
	-Wl,-install_name,@rpath/$(@F)
HOST_EXPORT       = -Wl,-export_dynamic -Wl,-headerpad_max_install_names
HOST_RPATH        = -Wl,-rpath,@loader_path/runtime \
	-Wl,-rpath,@loader_path/lib -Wl,-rpath,@loader_path/../Resources/runtime \
	-Wl,-rpath,@loader_path/../Resources/lib \
	-Wl,-rpath,@loader_path/.deps/lib
HOST_TEST_RPATH   = -Wl,-rpath,@loader_path/../.deps/lib
LUNARIA_LIBDIRS   = -L.

OPENH264_SO      ?= runtime/libopenh264.dylib
OPENH264_ARCH    ?= mac-$(if $(filter x86_64,$(or $(MAC_TARGET_ARCH),$(shell uname -m))),x64,arm64)
OPENH264_URL      = https://ciscobinary.openh264.org/libopenh264-$(OPENH264_VERSION)-$(OPENH264_ARCH).dylib.bz2
PTHREAD_SRC       = src/lib/stub.c
PTHREAD_CPPFLAGS  = -DLUNARIA_STUB_SVC_RUNTIME
# Android libc calls are handled by arm_exec's guest ABI on macOS too.  The
# Linux libc shim uses Linux syscalls and signal layouts and cannot be built
# against the macOS SDK.
LIBC_SRC          = src/lib/stub.c
LIBC_CPPFLAGS     = -DLUNARIA_STUB_SVC_RUNTIME -DLUNARIA_SVC_LIBC
HOST_AUDIO_LIBS   =
HOST_BIONIC_LIBC  =
else
# luna_wm_v1 client (window icon: GLFW 3.4 cannot set one on Wayland) lives
# with the shell that owns the protocol.
LUNA_WM_DIR       ?= ../luna-shell/ui
HOST_CPPFLAGS     = $(shell pkg-config --cflags glfw3 wayland-client) -I$(LUNA_WM_DIR)
HOST_GL_LIBS      = -lEGL -lGLESv2
HOST_Z_LIBS       = -lz
HOST_WINDOW_LIBS  = $(shell pkg-config --libs glfw3 wayland-client)
HOST_CRYPTO_LIBS  = $(LUNA_TLS_LIB)
HOST_CHARSET_LIBS     =
HOST_DL_LIBS      = -ldl
HOST_SYSTEM_DL_LIBS = -ldl
HOST_RT_LIBS      = -lrt
# The sound card, through src/alsa.h.  ALSA is the kernel's own audio API on
# GNU/Linux — no daemon, no client library beyond this one.
HOST_AUDIO_LIBS   = -lasound
HOST_LIBC_LIBS    = $(shell pkg-config --libs libbsd libunwind)
HOST_LIBC_LDFLAGS = -Wl,-wrap,_IO_file_xsputn
HOST_SO_LDFLAGS   = -Wl,-soname,$(@F)
HOST_EXPORT       = -rdynamic
HOST_RPATH        = -Wl,--disable-new-dtags,-rpath,'$$ORIGIN/runtime:$$ORIGIN/lib' \
	-Wl,-rpath,$(PREFIX)$(LIBDIR)$(RUNTIMEDIR)
HOST_TEST_RPATH   =
# Guest Android stubs live in runtime/, but -Lruntime must not appear on the
# host executable link line: ld would resolve -lc to runtime/libc.so (the guest
# bionic shim) instead of the system libc. JVM is linked by its explicit
# path and SONAME; libdl/libpthread retain the aliases in the source root.
LUNARIA_LIBDIRS   = -L.
OPENH264_SO      ?= runtime/libopenh264.so
OPENH264_ARCH    ?= linux64
OPENH264_ABI      = 7
ifdef OPENH264_CACHE_DIR
OPENH264_CACHED_SO = $(OPENH264_CACHE_DIR)/$(OPENH264_VERSION)/$(OPENH264_ARCH)/libopenh264.so
OPENH264_LEGACY_SO = $(OPENH264_CACHE_DIR)/abi-$(OPENH264_ABI)/$(OPENH264_ARCH)/libopenh264.so
endif
OPENH264_URL      = https://ciscobinary.openh264.org/libopenh264-$(OPENH264_VERSION)-$(OPENH264_ARCH).$(OPENH264_ABI).so.bz2
PTHREAD_SRC       = src/lib/pthread.c
HOST_BIONIC_LIBC  = runtime/libc.so
endif

ifneq (,$(filter src/lunaria_windows.c,$(LUNA_OS_SRC)))
# Guest synchronization runs in the emulator's SVC scheduler, as on macOS.
PTHREAD_SRC = src/lib/stub.c
PTHREAD_CPPFLAGS = -DLUNARIA_STUB_SVC_RUNTIME
LIBC_SRC = src/lib/stub.c
LIBC_CPPFLAGS = -DLUNARIA_STUB_SVC_RUNTIME -DLUNARIA_SVC_LIBC
HOST_LIBC_LIBS =
HOST_LIBC_LDFLAGS =
HOST_RT_LIBS =
HOST_AUDIO_LIBS =
HOST_BIONIC_LIBC =
HOST_SYSTEM_DL_LIBS =
HOST_RPATH =
HOST_TEST_RPATH =
HOST_EXPORT = $(BUILD_DIR)/lunaria.def
# Prefer nm next to $(CC) so llvm-mingw is not mixed with a system gcc-nm.
HOST_NM = $(shell \
	cc=$$(command -v $(firstword $(CC))); \
	bindir=$$(dirname "$$cc"); \
	pref=$$(basename "$$cc"); pref=$${pref%g++}; pref=$${pref%gcc}; \
	for cand in "$${pref}gcc-nm" "$${pref}nm" nm; do \
		[ -x "$$bindir/$$cand" ] && { echo "$$bindir/$$cand"; exit 0; }; \
	done; \
	$(CC) -print-prog-name=nm)
HOST_SO_LDFLAGS = -Wl,--export-all-symbols
HOST_LINK_ALIASES =
# Filled in below once WINDOWS_*_OBJS are known.  Not a single -r object:
# llvm-mingw's lld (COFF) rejects relocatable links (`-r`).
HOST_DL_LIBS =
HOST_JVM_LIB =
LUNARIA_LIBDIRS =
# Windows needs UCRT for per-thread locales and UTF-8 conversion.
WINDOWS_CRT_FLAGS ?= -mcrtdll=ucrt
CPPFLAGS += $(WINDOWS_CRT_FLAGS)
# Target Windows 10+. llvm-mingw still defaults to an older _WIN32_WINNT, which
# hides GetCurrentThreadStackLimits, FileDispositionInfoEx, and
# EnumDynamicTimeZoneInformation used by lunaria_windows.c.
CPPFLAGS += -D_WIN32_WINNT=0x0A00 -DWINVER=0x0A00
# Unicode data is compiled in; Windows supplies timezone and code-page APIs.
HOST_CHARSET_LIBS =
WINDOWS_ENTRY_FLAGS = -municode
HOST_NATIVE_LIBS = -lonecore -lws2_32 -ladvapi32 -lpsapi -lwinmm -lntdll -lgdi32 -liphlpapi -lregex -lbcrypt -lole32 -lshell32 -luuid -lcrypt32
WINDOWS_CMAKE_GENERATOR ?= Ninja
# FMT_CONSTEVAL=: bundled fmt 10.x fails Clang 20+ consteval checks (same as Darwin).
DYNARMIC_CMAKE_FLAGS += -G "$(WINDOWS_CMAKE_GENERATOR)" \
	-DCMAKE_SYSTEM_NAME=Windows -DCMAKE_SYSTEM_PROCESSOR=AMD64 \
	-DCMAKE_C_COMPILER=$(CC) -DCMAKE_CXX_COMPILER=$(CXX) \
	-DCMAKE_C_FLAGS="$(WINDOWS_CRT_FLAGS)" \
	-DCMAKE_CXX_FLAGS="$(WINDOWS_CRT_FLAGS) -DFMT_CONSTEVAL=" \
	-DDYNARMIC_USE_LLVM=OFF
OPENH264_SO = runtime/openh264.dll
OPENH264_ARCH = win64
OPENH264_URL = https://ciscobinary.openh264.org/openh264-$(OPENH264_VERSION)-$(OPENH264_ARCH).dll.bz2
LUNARIA_BIN = lunaria.exe
else
LUNARIA_BIN = lunaria
endif

# luna_ossl must come first: host include dirs (e.g. MSYS2 ucrt64) can carry real
# OpenSSL headers whose STACK_OF(X509) is a distinct type from luna_ossl's.
CPPFLAGS := -I$(LUNA_TLS_DIR)/luna_ossl $(CPPFLAGS) $(HOST_CPPFLAGS)

$(BUILD_DIR)/tls/%.o: $(LUNA_TLS_DIR)/%.c $(LUNA_TLS_HDR)
	@mkdir -p $(@D)
	$(CC) $(LUNA_TLS_CFLAGS) $(WINDOWS_CRT_FLAGS) -c $< -o $@
$(LUNA_TLS_LIB): $(LUNA_TLS_OBJ)
	$(RM) $@
	$(AR) rcs $@ $(LUNA_TLS_OBJ)

bins = $(LUNARIA_BIN)
libs = runtime/libpthread.so runtime/libdl.so runtime/libc.so runtime/libandroid.so \
       runtime/liblog.so runtime/libEGL.so runtime/libOpenSLES.so runtime/libjvm.so \
       runtime/libm.so runtime/libz.so runtime/libmediandk.so runtime/libGLESv3.so
ifneq (,$(filter src/lunaria_windows.c,$(LUNA_OS_SRC)))
# Guest platform libraries are answered by arm_exec's SVC/ABI layer. Link
# host implementations into the executable; no host runtime DLLs are needed.
libs =
endif

# The H.264 decoder is part of a working build, not an optional extra: a title
# whose intro is an .mp4 waits on that movie, so a build without it stops at the
# splash for a reason that looks nothing like a missing decoder.  It is a
# download rather than a compile — see fetch-openh264 below for why it cannot be
# vendored — so it is cheap to have and expensive to forget.
ifeq ($(LUNA_OS_NAME),Darwin)
all: macos-deps
	$(MAKE) host-all
else
all: host-all
endif

# The guest's libm/libc must be the real AArch64 ones: with the emulator's trap
# stubs every pow/sincosf leaves the JIT.  A file target, so it costs nothing
# once fetched.
host-all: $(bins) $(OPENH264_SO) $(FRAMEWORK_RES) syslib-core

# Preserve the documented target when the Windows linker writes an .exe.
ifeq ($(LUNARIA_BIN),lunaria.exe)
.PHONY: lunaria
lunaria: $(LUNARIA_BIN)
endif

macos-deps:
ifneq ($(MACOS_CROSS),1)
	sh scripts/fetch-macos-deps.sh
	sh scripts/build-macos-glfw.sh
endif

# https://developer.android.com/ndk/guides/abis
# https://android.googlesource.com/platform/ndk/+/ics-mr0/docs/STANDALONE-TOOLCHAIN.html
# https://android.googlesource.com/platform/ndk/+/ics-mr0/docs/CPU-ARCH-ABIS.html
# you can also try compiling with your custom ABI with the all target,
# but compatibility with android binaries is not guaranteed

# ---------------------------------------------------------------------------
# Real AArch64 Android platform libraries for the guest.
#
# Everything the emulator answers with an SVC thunk costs the guest a JIT exit,
# and libm alone -- pow and sincosf -- measured 40% of every exit Cross Worlds
# made.  Those are pure arithmetic that has no business leaving the JIT: give
# the guest the same code a device runs and it stays inside it.
#
# The files are bionic's arm64 libm/libc, which Google ships inside the SDK
# build-tools archive (the renderscript intermediates are real AArch64 objects,
# unlike the NDK sysroot stubs, which carry no code).  A local SDK or NDK is
# used when there is one, so this only reaches the network when it has to.
# libz and liblunaria_guest.so still need a local NDK toolchain to link.
SYSLIB_DIR    ?= syslib-arm64
SYSLIB_LIBM   := $(SYSLIB_DIR)/libm.so
SYSLIB_LIBC   := $(SYSLIB_DIR)/libc-pure.so
SYSLIB_LIBZ   := $(SYSLIB_DIR)/libz.so
BUILD_TOOLS_ZIP ?= build-tools_r34-linux.zip
BUILD_TOOLS_URL ?= https://dl.google.com/android/repository/$(BUILD_TOOLS_ZIP)
BUILD_TOOLS_CACHE ?= $(BUILD_DIR)/$(BUILD_TOOLS_ZIP)

# Android NDK sysroot (headers + libz.a), fetched on demand when no local NDK
# is found.  Google only ships an x86_64 NDK, so only the sysroot is extracted
# and the host clang/lld cross-compile with --target=aarch64-linux-android21.
NDK_VERSION   ?= r27c
NDK_ZIP       ?= android-ndk-$(NDK_VERSION)-linux.zip
NDK_URL       ?= https://dl.google.com/android/repository/$(NDK_ZIP)
NDK_FETCH_DIR ?= $(CURDIR)/.deps/ndk
NDK_SYSROOT   := $(NDK_FETCH_DIR)/android-ndk-$(NDK_VERSION)/toolchains/llvm/prebuilt/linux-x86_64/sysroot
.PHONY: ndk-fetch
ndk-fetch:
	@set -e; \
	if [ -f "$(NDK_SYSROOT)/usr/lib/aarch64-linux-android/libz.a" ]; then exit 0; fi; \
	mkdir -p "$(NDK_FETCH_DIR)"; \
	zip="$(NDK_FETCH_DIR)/$(NDK_ZIP)"; \
	ok=0; \
	if [ -s "$$zip" ] && unzip -q -o "$$zip" 'android-ndk-$(NDK_VERSION)/toolchains/llvm/prebuilt/linux-x86_64/sysroot/*' -d "$(NDK_FETCH_DIR)"; then \
	    echo "ndk: using $$zip"; \
	    ok=1; \
	else \
	    echo "ndk: fetching $(NDK_URL)"; \
	fi; \
	for attempt in 1 2 3 4 5 6; do \
	    [ $$ok = 0 ] || break; \
	    if curl -fL --retry 5 --retry-all-errors --retry-delay 2 -C - -o "$$zip" "$(NDK_URL)" \
	       && unzip -q -o "$$zip" 'android-ndk-$(NDK_VERSION)/toolchains/llvm/prebuilt/linux-x86_64/sysroot/*' -d "$(NDK_FETCH_DIR)"; then \
	        ok=1; break; \
	    fi; \
	    echo "ndk: attempt $$attempt failed; retrying" >&2; \
	    [ $$attempt -lt 3 ] || rm -f "$$zip"; \
	    sleep 3; \
	done; \
	[ $$ok = 1 ] || { echo "ndk: download failed" >&2; exit 1; }; \
	rm -f "$$zip"; \
	test -f "$(NDK_SYSROOT)/usr/lib/aarch64-linux-android/libz.a" || { echo "ndk: sysroot extraction failed" >&2; exit 1; }

syslib: $(SYSLIB_LIBM) $(SYSLIB_LIBC) $(SYSLIB_LIBZ)

# Downloadable without an NDK (build-tools zip). Used by Windows dist when the
# optional NDK pieces are missing.
syslib-core: $(SYSLIB_LIBM) $(SYSLIB_LIBC) $(SYSLIB_ART)

# Extract one renderscript arm64-v8a DSO into $@.  $1 = archive member basename
# (libm.so / libc.so).  Shared zip cache avoids a second download for libc.
define SYSLIB_FETCH_RS
	@mkdir -p $(SYSLIB_DIR)
	@set -e; \
	found=""; \
	for root in "$$LUNARIA_ANDROID_SDK" "$$ANDROID_HOME" "$$ANDROID_SDK_ROOT" \
	            "$$HOME/Library/Android/sdk" "$$HOME/Android/Sdk" /root/image/android; do \
	    [ -n "$$root" ] || continue; \
	    cand=`find "$$root" -path '*/renderscript/lib/intermediates/arm64-v8a/$(1)' 2>/dev/null | head -1`; \
	    if [ -n "$$cand" ]; then found="$$cand"; break; fi; \
	done; \
	if [ -n "$$found" ]; then \
	    echo "syslib: using $$found"; \
	    cp "$$found" $@; \
	else \
	    mkdir -p $(BUILD_DIR); \
	    if [ ! -f "$(BUILD_TOOLS_CACHE)" ]; then \
	        echo "syslib: fetching $(BUILD_TOOLS_URL)"; \
	        sh scripts/download.sh "$(BUILD_TOOLS_URL)" "$(BUILD_TOOLS_CACHE)"; \
	    fi; \
	    entry=`unzip -Z1 "$(BUILD_TOOLS_CACHE)" '*/renderscript/lib/intermediates/arm64-v8a/$(1)' | head -1`; \
	    [ -n "$$entry" ] || { echo "syslib: no arm64 $(1) in the archive" >&2; exit 1; }; \
	    echo "syslib: extracting $$entry"; \
	    unzip -p "$(BUILD_TOOLS_CACHE)" "$$entry" > $@; \
	fi; \
	head -c 20 $@ | od -An -tu1 -j18 -N1 | grep -q 183 || \
	    { echo "syslib: $@ is not AArch64" >&2; rm -f $@; exit 1; }
	@echo "syslib: $@ ready"
endef

$(SYSLIB_LIBM):
	$(call SYSLIB_FETCH_RS,libm.so)

$(SYSLIB_LIBC):
	$(call SYSLIB_FETCH_RS,libc.so)

# NDK libz.so files are API stubs (their functions are eight-byte trap
# veneers), not executable device implementations.  The adjacent libz.a is
# the real Android C implementation.  Link all of it into one guest DSO so a
# guest-only consumers can use a complete implementation. Default platform
# zlib imports use the faster host SVC handlers as one consistent family.
$(SYSLIB_LIBZ):
	@mkdir -p $(SYSLIB_DIR)
	@set -e; \
	find_ndk() { \
	  for root in "$$LUNARIA_ANDROID_NDK" "$$ANDROID_NDK_HOME" "$$ANDROID_NDK_ROOT" \
	              "$$ANDROID_HOME/ndk" "$$ANDROID_SDK_ROOT/ndk" \
	              "$$HOME/Library/Android/sdk/ndk" "$$HOME/Android/Sdk/ndk" \
	              /root/image/android/ndk "$(NDK_FETCH_DIR)"; do \
	    [ -n "$$root" ] || continue; \
	    archive=`find "$$root" -path '*/sysroot/usr/lib/aarch64-linux-android/libz.a' 2>/dev/null | head -1`; \
	    [ -n "$$archive" ] && return 0; \
	  done; archive=""; return 1; \
	}; \
	find_ndk || { $(MAKE) --no-print-directory ndk-fetch && find_ndk; } || true; \
	[ -n "$$archive" ] || { echo "syslib: no Android NDK arm64 libz.a found" >&2; exit 1; }; \
	sysroot=$${archive%%/usr/lib/aarch64-linux-android/libz.a}; \
	toolroot=$${sysroot%/sysroot}; \
	compiler="$$toolroot/bin/aarch64-linux-android21-clang"; \
	if [ -x "$$compiler" ] && "$$compiler" --version >/dev/null 2>&1; then cc="$$compiler --target=aarch64-linux-android21"; \
	else cc="clang --target=aarch64-linux-android21 --sysroot=$$sysroot -fuse-ld=lld -nostdlib"; fi; \
	echo "syslib: linking Android $$archive"; \
	$$cc -shared -Wl,-soname,libz.so -Wl,--whole-archive \
	    "$$archive" -Wl,--no-whole-archive -o $@; \
	head -c 20 $@ | od -An -tu1 -j18 -N1 | grep -q 183 || \
	    { echo "syslib: $@ is not AArch64" >&2; rm -f $@; exit 1; }
	@echo "syslib: $@ ready"

# Guest-side platform code (src/lib/guest.c): Android libc routines that a
# device runs as in-process code, built for the guest instead of trapped.
# Override for a native cross clang with Bionic headers instead of an NDK.
GUEST_CC ?=
GUEST_CPPFLAGS ?=
GUEST_LDFLAGS ?=
SYSLIB_GUEST := $(SYSLIB_DIR)/liblunaria_guest.so
guestlib: $(SYSLIB_GUEST)
# liblunaria_guest.so (guest malloc, condition variables, pthread helpers) is
# built from src/lib/guest.c.  A plain `make` has to rebuild it when that file
# changes, or the emulator keeps running the previous allocator.
host-all: $(SYSLIB_GUEST)
$(SYSLIB_GUEST): src/lib/guest.c Makefile
	@mkdir -p $(SYSLIB_DIR)
	@set -e; \
	compiler="$(GUEST_CC)"; \
	if [ -z "$$compiler" ]; then \
	  find_cc() { \
	    for root in "$$LUNARIA_ANDROID_NDK" "$$ANDROID_NDK_HOME" "$$ANDROID_NDK_ROOT" \
	                "$$ANDROID_HOME/ndk" "$$ANDROID_SDK_ROOT/ndk" \
	                "$$HOME/Library/Android/sdk/ndk" "$$HOME/Android/Sdk/ndk" \
	                /root/image/android/ndk "$(NDK_FETCH_DIR)"; do \
	      [ -n "$$root" ] || continue; \
	      cand=`find "$$root" -name aarch64-linux-android21-clang 2>/dev/null | head -1`; \
	      [ -n "$$cand" ] || cand=`find "$$root" -path '*/prebuilt/*/bin/clang.exe' 2>/dev/null | head -1`; \
	      if [ -n "$$cand" ] && [ -x "$$cand" ] && "$$cand" --version >/dev/null 2>&1; then compiler="$$cand"; return 0; fi; \
	      sr=`find "$$root" -type d -path '*/prebuilt/*/sysroot' 2>/dev/null | head -1`; \
	      if [ -n "$$sr" ] && command -v clang >/dev/null 2>&1; then compiler="clang --sysroot=$$sr -fuse-ld=lld"; return 0; fi; \
	    done; return 1; \
	  }; \
	  find_cc || { $(MAKE) --no-print-directory ndk-fetch && find_cc; } || true; \
	fi; \
	[ -n "$$compiler" ] || { echo "guestlib: no Android NDK aarch64 clang found" >&2; exit 1; }; \
	$$compiler --target=aarch64-linux-android21 -std=c11 -O2 -fPIC -shared -fno-builtin-malloc -fno-builtin-free -fno-builtin-calloc -fno-builtin-realloc \
	    -U_FORTIFY_SOURCE -D_FORTIFY_SOURCE=0 \
	    -fno-stack-protector -mno-outline-atomics -Wall -Wextra -Isrc $(GUEST_CPPFLAGS) $(GUEST_LDFLAGS) \
	    -nostdlib -Wl,-soname,liblunaria_guest.so -Wl,-Bsymbolic -Wl,--no-undefined \
	    -Wl,--unresolved-symbols=ignore-in-object-files \
	    src/lib/guest.c -o $@
	@echo "guestlib: $@ ready"

# Zygote runtime images. libartbase also carries the VM's guest file transport.
ART_IMAGES := libart.so libartbase.so libdexfile.so libnativeloader.so
SYSLIB_ART := $(addprefix $(SYSLIB_DIR)/,$(ART_IMAGES))
artlib: $(SYSLIB_ART)
$(filter-out $(SYSLIB_DIR)/libartbase.so,$(SYSLIB_ART)): src/lib/stub.c Makefile
	@mkdir -p $(SYSLIB_DIR)
	clang -target aarch64-linux-gnu -fPIC -shared -nostdlib -nostdlibinc -ffreestanding -O1 \
	    -fuse-ld=lld -Wl,-soname,$(notdir $@) -Wall -Wextra \
	    -DLUNARIA_STUB_ART_IMAGE -DART_IMAGE_SYMBOL=lunaria_image_$(basename $(notdir $@)) $< -o $@

$(SYSLIB_DIR)/libartbase.so: src/lib/stub.c Makefile
	@mkdir -p $(SYSLIB_DIR)
	clang -target aarch64-linux-gnu -fPIC -shared -nostdlib -nostdlibinc -ffreestanding -O1 \
	    -fuse-ld=lld -Wl,-soname,libartbase.so -Wl,--hash-style=both -Wall -Wextra \
	    -DLUNARIA_STUB_ARTBASE $< -o $@

syslib-clean:
	rm -rf $(SYSLIB_DIR)

x86:
	$(MAKE) all \
	    CFLAGS="$(CFLAGS) -march=i686 -mtune=intel -mssse3 -mstackrealign -mfpmath=sse -m32" \
	    LDFLAGS="$(LDFLAGS) -march=i686 -m32"

x86_64:
	$(MAKE) all \
	    CFLAGS="$(CFLAGS) -march=x86-64 -msse4.2 -mpopcnt -m64 -mtune=intel -fPIC" \
	    LDFLAGS="$(LDFLAGS) -march=x86-64 -m64" \
	    CPPFLAGS="$(CPPFLAGS) -UANDROID_X86_LINKER -DANDROID_X86_64_LINKER"

armeabi:
	$(MAKE) all \
	    CFLAGS="$(CFLAGS) -march=armv5te -mthumb" \
	    LDFLAGS="$(LDFLAGS) -march=armv5te"

armeabi-v7a:
	$(MAKE) all \
	    CFLAGS="$(CFLAGS) -march=armv7-a -mfloat-abi=softfp -mthumb" \
	    LDFLAGS="$(LDFLAGS) -march=armv7-a -Wl,--fix-cortex-a8"

armeabi-v7a-neon:
	$(MAKE) all \
	    CFLAGS="$(CFLAGS) -march=armv7-a -mfloat-abi=softfp -mthumb -mfpu=neon" \
	    LDFLAGS="$(LDFLAGS) -march=armv7-a -Wl,--fix-cortex-a8"

arm64-v8a:
	$(MAKE) all \
	    CPPFLAGS="$(CPPFLAGS) -UANDROID_X86_LINKER -DANDROID_AARCH64_LINKER"

runtime/libpthread.so: $(PTHREAD_SRC)
	mkdir -p runtime
	$(CC) $(CFLAGS) -fPIC $(CPPFLAGS) -D_GNU_SOURCE $(LDFLAGS) \
	    $(HOST_SO_LDFLAGS) -shared $(PTHREAD_CPPFLAGS) $(PTHREAD_SRC) -lpthread $(HOST_RT_LIBS) -o $@

runtime/libdl.so: src/linker/linker.h src/linker/linker_debug.h src/linker/dlfcn.c src/linker/linker.c
	mkdir -p runtime
	$(CC) $(CFLAGS) -fPIC $(CPPFLAGS) -D_GNU_SOURCE -DLINKER_DEBUG=1 -DRUNTIMEPATH='"$(PREFIX)$(LIBDIR)$(RUNTIMEDIR)"' \
	    -Wno-pedantic -Wno-variadic-macros -Wno-pointer-to-int-cast -Wno-int-to-pointer-cast -Wno-incompatible-pointer-types \
	    $(LDFLAGS) $(HOST_SO_LDFLAGS) -shared \
	    src/linker/dlfcn.c src/linker/linker.c \
	    $(HOST_SYSTEM_DL_LIBS) -lpthread -o $@

runtime/libc.so: src/linker/linker_debug.h $(LIBC_SRC)
	mkdir -p runtime
	$(CC) $(CFLAGS) -fPIC -Wno-deprecated-declarations $(CPPFLAGS) -D_GNU_SOURCE \
	    $(HOST_LIBC_LDFLAGS) $(LDFLAGS) $(HOST_SO_LDFLAGS) -shared \
	    $(LIBC_CPPFLAGS) $(LIBC_SRC) \
	    $(HOST_LIBC_LIBS) -o $@

# Small Android API stubs: one driver (src/lib/stub.c), one -DLUNARIA_STUB_* per .so
STUB_SO = $(CC) $(CFLAGS) -fPIC $(CPPFLAGS) $(LDFLAGS) $(HOST_SO_LDFLAGS) -Isrc/lib -shared src/lib/stub.c

runtime/libandroid.so:
	mkdir -p runtime
	$(STUB_SO) -DLUNARIA_STUB_ANDROID -o $@ $(HOST_WINDOW_LIBS) $(HOST_NATIVE_LIBS)

runtime/liblog.so: src/lib/stub.c src/lib/inc/log.c src/lib/inc/log_assert.h
	mkdir -p runtime
	$(STUB_SO) -DLUNARIA_STUB_LOG -o $@

.PHONY: log-assert-test
log-assert-test: $(BUILD_DIR)/test_log_assert
	$(BUILD_DIR)/test_log_assert

$(BUILD_DIR)/test_log_assert: test/log_assert_test.c src/lib/inc/log.c src/lib/inc/log_assert.h | $(BUILD_DIR)
	$(CC) -std=c11 -Wall -Wextra -Werror test/log_assert_test.c src/lib/inc/log.c -o $@

$(eval $(call GUEST_ABI_TEST,liblogassert,test/guest_log_assert.c,$(ABI32_CC),-std=c11))
.PHONY: guest-log-assert-test
guest-log-assert-test: lunaria $(BUILD_DIR)/liblogassert64.so $(BUILD_DIR)/liblogassert32.so
	@set -e; for abi in 64 32; do \
	    output="$(BUILD_DIR)/log-assert$$abi.log"; result=0; \
	    timeout -k 2s 15s env LUNARIA_MAX_FRAMES=1 ./lunaria "$(BUILD_DIR)/liblogassert$$abi.so" > "$$output" 2>&1 || result=$$?; \
	    test "$$result" = 134; \
	    rg -q -F '[android_log p=7 t=assert-test] int=42 str=hello wide=123456789abcdef0 tail=73' "$$output"; \
	    rg -q '\[abort\] #[0-9]+ pid=[0-9]+ tid=[0-9]+ scheduler_tid=[0-9]+ thread=.* abi=arm(64)? lr=0x[0-9a-f]{16}' "$$output"; \
	    ! rg -q -F 'FAIL assertion returned' "$$output"; \
	    echo "ARM$$abi liblog assert varargs and abort: PASS"; \
	done

runtime/libEGL.so:
	mkdir -p runtime
	$(STUB_SO) -DLUNARIA_STUB_EGL -D_GNU_SOURCE -o $@ $(HOST_GL_LIBS) $(HOST_WINDOW_LIBS) $(HOST_NATIVE_LIBS)

runtime/libOpenSLES.so: src/linker/linker_debug.h
	mkdir -p runtime
	$(CC) $(CFLAGS) -Wno-pedantic -fPIC $(CPPFLAGS) $(LDFLAGS) $(HOST_SO_LDFLAGS) -Isrc/lib -shared \
	    src/lib/stub.c -DLUNARIA_STUB_OPENSLES -o $@

# IMPORTANT: Do not add new dependencies for emulator/runtime API work.
# The user explicitly requires reusing existing code and dependencies.
# Do not add packages, libraries, downloads, or mandatory build tools as a
# shortcut. Implement missing Android/Java behavior in C with existing tools.
# IMPORTANT: The user requires ICU-independent number formatting. Do not add
# ICU compile/link flags or an ICU package dependency to implement DVM APIs.
PATH_GEOMETRY_SRC = src/dvm/dvm_path.c
DVM_SRC = src/apkpure.c src/dvm/calendar.c $(PATH_GEOMETRY_SRC) src/luna_unicode.c src/dvm/dex.c src/dvm/dvm.c src/dvm/dvm_runtime.c src/dvm/dvm_jni.c \
          src/dvm/dvm_net.c src/dvm/dvm_media.c src/dvm/regex.c src/dvm/charset.c src/dvm/apk_signers.c src/dvm/dvm_sqlite.c \
          src/webview_cdp.c
DVM_SRC += src/luna_process_ipc.c src/luna_certs.c
# Every header under src/ is an input of the emulator: dvm_runtime.c is a unity
# build that #includes the dvm_*.h family, so a hand-kept list silently misses new
# ones (an edited header then did not rebuild libjvm.so).  Track them all.
DVM_HDR = $(wildcard src/*.h src/dvm/*.h src/jvm/*.h src/unicode/*.h)
# The Dalvik bytecode emulator lives in libjvm.so: it is reached from jvm.c
# (a JNI call with no host stub) and it calls back out through the same JNI
# table, so the two have to be in one object.
# luna_overlay.o is linked in here, not only into the executable: the widget
# layer inside the VM publishes the document, and the swap path in arm_exec
# presents it.  Both sides then resolve to the same single instance of the
# engine — two copies would each hold half of the state.
# Link a new inode before replacing a runtime that may still be mapped.
JVM_SOURCES = src/jvm/jvm.c src/jvm/jni_stubs.c src/jvm/packages.c $(DVM_SRC)
ifeq ($(LUNA_OS_NAME),Linux)
# Both hosts link the same PIC implementation. Keep the component VM's
# globals local to its image, but use one host allocator and pthread runtime.
JVM_INPUTS = $(patsubst src/%.c,$(BUILD_DIR)/jvm/%.o,$(JVM_SOURCES))
$(BUILD_DIR)/jvm/jvm/jvm.o: src/linker/linker_debug.h
$(BUILD_DIR)/jvm/%.o: src/%.c $(DVM_HDR)
	@mkdir -p $(@D)
	$(CC) $(CFLAGS) $(SANITIZE) -fPIC $(CPPFLAGS) -D_GNU_SOURCE -Wno-pedantic -c $< -o $@
else
JVM_INPUTS = $(JVM_SOURCES)
endif
JVM_UI = $(BUILD_DIR)/luna_overlay.o $(BUILD_DIR)/luna_boot.o $(BUILD_DIR)/luna_ime.o $(BUILD_DIR)/luna_compositor.o $(BUILD_DIR)/luna_input.o
runtime/libjvm.so: src/linker/linker_debug.h $(JVM_INPUTS) $(DVM_HDR) $(JVM_UI)
	mkdir -p runtime
	$(CC) $(CFLAGS) $(SANITIZE) -fPIC $(CPPFLAGS) -D_GNU_SOURCE -Wno-pedantic $(LDFLAGS) $(HOST_SO_LDFLAGS) -shared \
	    $(JVM_INPUTS) $(JVM_UI) \
	    -lm $(HOST_CRYPTO_LIBS) $(HOST_CHARSET_LIBS) \
	    $(HOST_WINDOW_LIBS) $(HOST_NATIVE_LIBS) -lpthread \
	    $(HOST_GL_LIBS) $(HOST_Z_LIBS) -o $@.tmp
	mv -f $@.tmp $@

runtime/libm.so:
	mkdir -p runtime
	$(STUB_SO) -DLUNARIA_STUB_MATH -D_GNU_SOURCE -o $@ $(HOST_SYSTEM_DL_LIBS) -lm

runtime/libz.so:
	mkdir -p runtime
	$(STUB_SO) -DLUNARIA_STUB_ZLIB -D_GNU_SOURCE -o $@ $(HOST_SYSTEM_DL_LIBS) $(HOST_Z_LIBS)

runtime/libmediandk.so:
	mkdir -p runtime
	$(STUB_SO) -DLUNARIA_STUB_MEDIANDK -o $@

runtime/libGLESv3.so:
	mkdir -p runtime
	$(STUB_SO) -DLUNARIA_STUB_GLESV3 -D_GNU_SOURCE -o $@ $(HOST_GL_LIBS)

# trick linker to link against unversioned libs
libdl.so: runtime/libdl.so
	ln -sfn runtime/libdl.so $@
libpthread.so: runtime/libpthread.so
	ln -sfn runtime/libpthread.so $@

# arm_exec.o: compiled with C++20 and dynarmic headers; linked into lunaria
$(BUILD_DIR)/arm_exec.o: | $(BUILD_DIR)
$(BUILD_DIR)/arm_exec.o: src/arm_exec.cpp src/thirdparty/cats_vorbis.h src/luna_util.h src/arm_exec.h src/luna_media_codec.h src/lunaria_os.h src/luna_boot.h src/arm.h src/svc_ids.h src/lib/guest.c src/astc_decode.h src/etc_decode.h src/jvm/jvm.h src/binary128.h src/linker64.h $(DYNARMIC_LIB)
	$(CXX) -std=c++20 $(OPTFLAGS) -fPIC \
	    $(SANITIZE) \
	    $(DYNARMIC_INCS) \
	    $(CPPFLAGS) -D_GNU_SOURCE \
	    -c src/arm_exec.cpp -o $@

# Plain C11, and its own translation unit: the binary128 parser touches
# nothing else in the emulator.  Not macOS-only despite the reason it exists —
# AArch64 long double is binary128 on every host (see the file's header).
$(BUILD_DIR)/binary128.o: | $(BUILD_DIR)
$(BUILD_DIR)/binary128.o: src/binary128.c src/binary128.h
	$(CC) -std=c11 $(OPTFLAGS) -fPIC $(CPPFLAGS) -c src/binary128.c -o $@

test/test_pcm_queue: test/pcm_queue_test.c src/arm_exec.h
	$(CC) -std=c11 $(OPTFLAGS) -Wall -Wextra -Isrc test/pcm_queue_test.c -o $@

.PHONY: pcm-queue-test
pcm-queue-test: test/test_pcm_queue
	./test/test_pcm_queue

# Override SL_TEST_CC with the NDK's aarch64-linux-android21-clang path.
SL_TEST_CC ?= $(firstword $(wildcard $(LUNARIA_ANDROID_NDK)/toolchains/llvm/prebuilt/*/bin/aarch64-linux-android21-clang $(ANDROID_NDK_HOME)/toolchains/llvm/prebuilt/*/bin/aarch64-linux-android21-clang /root/image/android/ndk/*/toolchains/llvm/prebuilt/*/bin/aarch64-linux-android21-clang))
test/libslqueuetest.so: test/opensles_queue_test.c
	@test -n "$(SL_TEST_CC)" || { echo "Set SL_TEST_CC to the Android NDK compiler" >&2; exit 1; }
	"$(SL_TEST_CC)" -std=c11 -shared -fPIC -nostdlib -mno-outline-atomics -O1 -Wl,--unresolved-symbols=ignore-all $< -o $@

SL_TEST_CC32 ?= $(subst aarch64-linux-android21-clang,armv7a-linux-androideabi21-clang,$(SL_TEST_CC))
test/libslqueuetest32.so: test/opensles_queue_test.c
	@test -n "$(SL_TEST_CC32)" || { echo "Set SL_TEST_CC32 to the Android NDK compiler" >&2; exit 1; }
	"$(SL_TEST_CC32)" -std=c11 -shared -fPIC -nostdlib -O1 -Wl,--unresolved-symbols=ignore-all $< -o $@

.PHONY: opensles-queue-test32
opensles-queue-test32: lunaria test/libslqueuetest32.so
	LD_LIBRARY_PATH="$(CURDIR):$(CURDIR)/runtime" LUNARIA_ALSA_DEVICE=null LUNARIA_MAX_FRAMES=120 timeout 20s ./lunaria test/libslqueuetest32.so > .slqueuetest32.out 2>&1
	@rg 'slqueuetest' .slqueuetest32.out
	@rg -q 'RESULT PASS' .slqueuetest32.out && ! rg -q 'slqueuetest.*FAIL|NoExecuteFault' .slqueuetest32.out

.PHONY: opensles-queue-test
$(BUILD_DIR)/opensles64/libmain.so: test/libslqueuetest.so
	mkdir -p $(@D)
	cp $< $@

opensles-queue-test: lunaria $(BUILD_DIR)/opensles64/libmain.so $(BUILD_DIR)/native-activity/classes.dex
	ANDROID_PACKAGE_CODE_PATH="$(BUILD_DIR)/native-activity" ANDROID_LAUNCH_ACTIVITY=test.NativeActivityFixture \
	    LD_LIBRARY_PATH="$(CURDIR):$(CURDIR)/runtime" LUNARIA_ALSA_DEVICE=null LUNARIA_MAX_FRAMES=120 ./lunaria $(BUILD_DIR)/opensles64/libmain.so > .slqueuetest.out 2>&1
	@rg 'slqueuetest' .slqueuetest.out
	@rg -q 'RESULT PASS' .slqueuetest.out && ! rg -q 'slqueuetest.*FAIL|NoExecuteFault' .slqueuetest.out

$(BUILD_DIR)/linker64.o: | $(BUILD_DIR)
$(BUILD_DIR)/linker64.o: src/linker64.c src/luna_vm.h src/jvm/jvm.h src/jvm/jni.h src/linker64.h
	$(CC) -std=c11 $(OPTFLAGS) -fPIC $(CPPFLAGS) -D_GNU_SOURCE -c src/linker64.c -o $@

# arm.o: code common to the ARM32 and ARM64 execution paths, C11.  Currently
# the ARM execution lock; anything else neither path owns alone belongs here
# rather than in a file of its own.
$(BUILD_DIR)/arm.o: | $(BUILD_DIR)
$(BUILD_DIR)/arm.o: src/arm.c src/luna_vm.h src/jvm/jvm.h src/jvm/jni.h src/arm.h src/lunaria_os.h
	$(CC) $(CFLAGS) $(CPPFLAGS) -D_GNU_SOURCE -c src/arm.c -o $@

# Standalone C11 check of the table read by concurrent JIT translators.
.PHONY: guest-rx-test
guest-rx-test: test/guest_rx_test.c src/arm.h | $(BUILD_DIR)
	$(CC) -std=c11 -O2 -Wall -Wextra -Werror -pthread $< -o $(BUILD_DIR)/guest_rx_test
	$(BUILD_DIR)/guest_rx_test

# The Vulkan bridge (luna_vulkan.c): the host's libvulkan is opened at run
# time, so nothing links against it.  The command table is generated from
# vk.xml by scripts/gen_vk_commands.py.
# Bridge to a local qfkey remote-desktop host (luna_qfkey.h): lives in the
# lunaria executable beside arm_exec.o, which feeds it frames and takes input.
$(BUILD_DIR)/luna_qfkey.o: | $(BUILD_DIR)
$(BUILD_DIR)/luna_qfkey.o: src/luna_qfkey.c src/luna_qfkey.h src/arm_exec.h
	$(CC) $(CFLAGS) $(CPPFLAGS) -D_GNU_SOURCE -c src/luna_qfkey.c -o $@

# luna_media_codec.h is declarations plus, under LUNA_MEDIA_CODEC_IMPLEMENTATION,
# the implementation: this object is the one translation unit that has it.
$(BUILD_DIR)/luna_media_codec.o: src/luna_media_codec.h src/lunaria_os.h src/dvm/dvm_media.h | $(BUILD_DIR)
	$(CC) $(CFLAGS) $(CPPFLAGS) -D_GNU_SOURCE -DLUNA_MEDIA_CODEC_IMPLEMENTATION -DLUNA_MEDIA_CODEC_DECODERS -x c -c src/luna_media_codec.h -o $@

$(BUILD_DIR)/luna_vulkan.o: | $(BUILD_DIR)
$(BUILD_DIR)/luna_vulkan.o: src/luna_vulkan.c src/luna_vulkan_cmds.h src/arm_exec.h src/luna_boot.h src/luna_qfkey.h
	$(CC) $(CFLAGS) $(CPPFLAGS) -D_GNU_SOURCE -c src/luna_vulkan.c -o $@

# loader.o: compiled as C11 (arm_exec.h is C-compatible)
$(BUILD_DIR)/loader.o: | $(BUILD_DIR)
$(BUILD_DIR)/loader.o: src/loader.c src/linker64.h src/lunaria_os.h src/arm_exec.h src/arm.h src/jvm/jvm.h src/jvm/jni.h src/luna_vm.h
	$(CC) $(CFLAGS) $(CPPFLAGS) -D_GNU_SOURCE -c src/loader.c -o $@

# luna_overlay.o: the emulator's own UI surface, backed by luna-ui.  Built with
# the project's own warning set relaxed — luna-ui.h is a 680 KB single-header
# library from another tree, and its diagnostics are not this build's to fix.
LUNA_UI_DIR ?= src/luna-ui
# Translations of its file dialog.
LANG_CSV := $(wildcard $(LUNA_UI_DIR)/lang/luna-window.csv)
LANG_OUT := $(BUILD_DIR)/luna-lang.h
-include $(LUNA_UI_DIR)/lang/lang.mk
$(BUILD_DIR)/luna_overlay.o: | $(BUILD_DIR)
$(BUILD_DIR)/luna_overlay.o: src/luna_overlay.c src/luna_boot.h src/lunaria_os.h src/arm_exec.h src/dvm/dvm.h $(LUNA_UI_DIR)/luna-ui.h $(LUNA_UI_DIR)/luna-window.h $(LANG_HEADER)
	$(CC) -std=c11 $(OPTFLAGS) $(LANG_FLAGS) -fPIC $(CPPFLAGS) -I$(LUNA_UI_DIR) -D_GNU_SOURCE \
	    -Wno-unused-function -Wno-unused-variable -Wno-sign-compare \
	    -c src/luna_overlay.c -o $@

# The boot card.  It calls luna-ui but does not define its implementation —
# luna_overlay.o is the one translation unit that does, and both land in
# libjvm.so, so the engine is linked once.
$(BUILD_DIR)/luna_ime.o: | $(BUILD_DIR)
$(BUILD_DIR)/luna_ime.o: src/luna_ime.c src/luna_boot.h $(LUNA_UI_DIR)/luna-ui.h
	$(CC) -std=c11 $(OPTFLAGS) -fPIC $(CPPFLAGS) -I$(LUNA_UI_DIR) -D_GNU_SOURCE \
	    -Wno-unused-function -Wno-unused-variable -Wno-sign-compare \
	    -c src/luna_ime.c -o $@

$(BUILD_DIR)/luna_input.o: src/luna_input.c src/luna_boot.h | $(BUILD_DIR)
	$(CC) -std=c11 $(OPTFLAGS) -fPIC $(CPPFLAGS) -c $< -o $@

$(BUILD_DIR)/loader.o: src/luna_boot.h

# The window's compositor (luna_boot.h): in libjvm.so beside the
# overlay it draws, so both sides reach one instance of it.
$(BUILD_DIR)/luna_compositor.o: | $(BUILD_DIR)
$(BUILD_DIR)/luna_compositor.o: src/luna_compositor.c src/arm_exec.h src/luna_boot.h src/luna_qfkey.h src/lunaria_os.h
	$(CC) -std=c11 $(OPTFLAGS) -fPIC $(CPPFLAGS) -D_GNU_SOURCE -Wall -Wextra \
	    -c src/luna_compositor.c -o $@

$(BUILD_DIR)/luna_boot.o: | $(BUILD_DIR)
$(BUILD_DIR)/luna_boot.o: src/luna_boot.c src/luna_boot.h src/luna_qfkey.h src/lunaria_os.h $(LUNA_UI_DIR)/luna-ui.h
	$(CC) -std=c11 $(OPTFLAGS) -fPIC $(CPPFLAGS) -I$(LUNA_UI_DIR) -D_GNU_SOURCE \
	    -Wno-unused-function -Wno-unused-variable -Wno-sign-compare \
	    -c src/luna_boot.c -o $@

# lunaria: link with g++ so arm_exec.o (C++) and dynarmic (C++) are handled correctly
$(BUILD_DIR)/lunaria_os.o: | $(BUILD_DIR)
$(BUILD_DIR)/lunaria_os.o: $(LUNA_OS_SRC) src/lunaria_os.h src/lunaria_posix.h src/alsa.h
	$(CC) $(CFLAGS) $(CPPFLAGS) \
	    -c $(LUNA_OS_SRC) -o $@
ifneq (,$(filter src/lunaria_windows.c,$(LUNA_OS_SRC)))
endif

$(BUILD_DIR)/lunaria_file.o: src/lunaria_file.c src/lunaria_file.h src/lunaria_os.h | $(BUILD_DIR)
	$(CC) $(CFLAGS) $(CPPFLAGS) -D_GNU_SOURCE -c src/lunaria_file.c -o $@

.PHONY: temp-cleanup-test
temp-cleanup-test: test/temp_cleanup_test.c src/lunaria_file.c src/lunaria_file.h src/lunaria_os.h | $(BUILD_DIR)
	$(CC) -std=c11 -D_GNU_SOURCE -Wall -Wextra -Werror -Isrc test/temp_cleanup_test.c src/lunaria_file.c -lpthread -o $(BUILD_DIR)/temp_cleanup_test
	$(BUILD_DIR)/temp_cleanup_test

.PHONY: poly-ops-test
poly-ops-test: test/poly_ops_test.c $(PATH_GEOMETRY_SRC) | $(BUILD_DIR)
	$(CC) -std=c11 -g -O1 -Wall -Wextra -Wpedantic -Werror $(DVM_TEST_SAN) $< -lm -o $(BUILD_DIR)/poly_ops_test
	ASAN_OPTIONS=detect_leaks=0 $(BUILD_DIR)/poly_ops_test

.PHONY: path-geometry-test
path-geometry-test: test/path_geometry_test.c $(PATH_GEOMETRY_SRC) src/dvm/dvm_lib.h | $(BUILD_DIR)
	$(CC) -std=c11 -g -O1 -Wall -Wextra $(DVM_TEST_SAN) -Isrc test/path_geometry_test.c $(PATH_GEOMETRY_SRC) -lm -o $(BUILD_DIR)/path_geometry_test
	ASAN_OPTIONS=detect_leaks=0 $(BUILD_DIR)/path_geometry_test

.PHONY: path-boolean-alloc-test
path-boolean-alloc-test: test/path_boolean_alloc_test.c $(PATH_GEOMETRY_SRC) src/dvm/dvm_lib.h | $(BUILD_DIR)
	$(CC) -std=c11 -g -O1 -Wall -Wextra $(DVM_TEST_SAN) -Isrc test/path_boolean_alloc_test.c $(PATH_GEOMETRY_SRC) -Wl,--wrap=malloc,--wrap=calloc,--wrap=realloc -lm -o $(BUILD_DIR)/path_boolean_alloc_test
	ASAN_OPTIONS=detect_leaks=0 $(BUILD_DIR)/path_boolean_alloc_test

$(BUILD_DIR)/aeabi-memory32.so: test/aeabi_memory_test.c | $(BUILD_DIR)
	$(ABI32_HFBARE_CC) -std=c11 -o $@ $<
.PHONY: aeabi-memory-test
aeabi-memory-test: lunaria $(BUILD_DIR)/aeabi-memory32.so
	@python3 test/run_guest_results.py $(BUILD_DIR)/aeabi-memory32.so

$(BUILD_DIR)/execute-fault32.so: test/guest_execute_fault_test.c | $(BUILD_DIR)
	$(ABI32_HFBARE_CC) -std=c11 -o $@ $<
$(BUILD_DIR)/execute-fatal32.so: test/guest_execute_fault_test.c | $(BUILD_DIR)
	$(ABI32_HFBARE_CC) -std=c11 -DGUEST_EXECUTE_FATAL -Wno-unused-function -o $@ $<
$(BUILD_DIR)/execute-fault64.so: test/guest_execute_fault_test.c | $(BUILD_DIR)
	$(ABI64_ANDROID_CC) -std=c11 -o $@ $<
$(BUILD_DIR)/execute-fatal64.so: test/guest_execute_fault_test.c | $(BUILD_DIR)
	$(ABI64_ANDROID_CC) -std=c11 -DGUEST_EXECUTE_FATAL -Wno-unused-function -o $@ $<
$(BUILD_DIR)/data-fatal64.so: test/guest_execute_fault_test.c | $(BUILD_DIR)
	$(ABI64_ANDROID_CC) -std=c11 -DGUEST_EXECUTE_FATAL -DGUEST_DATA_FATAL -Wno-unused-function -o $@ $<
$(BUILD_DIR)/constructor-fatal64.so: test/guest_execute_fault_test.c | $(BUILD_DIR)
	$(ABI64_ANDROID_CC) -std=c11 -DGUEST_EXECUTE_FATAL -DGUEST_DATA_FATAL -DGUEST_CTOR_FATAL -Wno-unused-function -o $@ $<
.PHONY: execute-fault-test
execute-fault-test: lunaria $(BUILD_DIR)/execute-fault32.so $(BUILD_DIR)/execute-fatal32.so $(BUILD_DIR)/execute-fault64.so $(BUILD_DIR)/execute-fatal64.so $(BUILD_DIR)/data-fatal64.so $(BUILD_DIR)/constructor-fatal64.so
	@python3 test/run_guest_results.py $(BUILD_DIR)/execute-fault32.so $(BUILD_DIR)/execute-fault64.so
	@for fixture in $(BUILD_DIR)/execute-fatal32.so $(BUILD_DIR)/execute-fatal64.so $(BUILD_DIR)/data-fatal64.so $(BUILD_DIR)/constructor-fatal64.so; do \
	  python3 -c 'import pathlib,subprocess,sys; p=subprocess.run(["./lunaria",sys.argv[1]],stdout=subprocess.PIPE,stderr=subprocess.STDOUT,timeout=30); out=p.stdout.decode(errors="replace"); pathlib.Path(sys.argv[1]+".out").write_text(out); ok=p.returncode==139 and ("Fatal signal 11 (SIGSEGV), code 1, fault addr 0x00000000" in out or "Fatal signal 11 (SIGSEGV), code 1 (SEGV_MAPERR), fault addr 0x10000000000000 in tid " in out) and "RESULT FAIL" not in out and "retired: NULL" not in out and "host-abort" not in out; print(pathlib.Path(sys.argv[1]).name+": "+("PASS" if ok else "FAIL")); sys.exit(0 if ok else 1)' "$$fixture" || exit $$?; \
	done

$(eval $(call GUEST_ABI_TEST,guest-dac,test/guest_dac_test.c,$(ABI32_HFBARE_CC),-std=c11))

.PHONY: guest-dac-test
guest-dac-test: lunaria $(BUILD_DIR)/guest-dac64.so $(BUILD_DIR)/guest-dac32.so test/dvm_test.dex
	@mkdir -p $(BUILD_DIR)/guest-dac-pkg $(BUILD_DIR)/guest-dac-self/device-root/data/data/com.example.other/files $(BUILD_DIR)/guest-dac-self/device-root/data/data/com.example.other/private $(BUILD_DIR)/guest-dac-self/files
	@cp test/dvm_test.dex $(BUILD_DIR)/guest-dac-pkg/classes.dex
	@chmod 755 $(BUILD_DIR)/guest-dac-self/device-root/data/data/com.example.other $(BUILD_DIR)/guest-dac-self/device-root/data/data/com.example.other/files
	@chmod 700 $(BUILD_DIR)/guest-dac-self/device-root/data/data/com.example.other/private
	@env LUNARIA_PACKAGES=none ANDROID_PACKAGE_NAME=com.example.self \
	    LUNARIA_GUEST_ROOT="$(abspath $(BUILD_DIR))/guest-dac-self/device-root" \
	    ANDROID_FILES_DIR="$(abspath $(BUILD_DIR))/guest-dac-self/files" \
	    ANDROID_PACKAGE_CODE_PATH="$(abspath $(BUILD_DIR))/guest-dac-pkg" \
	    python3 test/run_guest_results.py $(BUILD_DIR)/guest-dac64.so $(BUILD_DIR)/guest-dac32.so

.PHONY: symlink-file-test
symlink-file-test: test/symlink_file_test.c src/lunaria_file.c src/lunaria_file.h src/lunaria_os.h $(BUILD_DIR)/lunaria_os.o | $(BUILD_DIR)
	$(CC) -std=c11 $(OPTFLAGS) -D_GNU_SOURCE -Wall -Wextra -Werror -Isrc test/symlink_file_test.c src/lunaria_file.c $(BUILD_DIR)/lunaria_os.o $(CPPFLAGS) $(HOST_TEST_RPATH) -lm $(HOST_WINDOW_LIBS) $(HOST_AUDIO_LIBS) $(HOST_SYSTEM_DL_LIBS) $(HOST_GL_LIBS) -lpthread -o test/symlink_file_test
	test/symlink_file_test

$(BUILD_DIR)/arm_exec.o: src/lunaria_file.h src/lib/inc/log_assert.h

# Debian/Ubuntu keep the Mach-O linker only under /usr/lib/llvm-N/bin (and as
# ld64.lld-N), not as /usr/bin/ld64.lld.
LD64_LLD ?= $(or $(firstword $(shell command -v ld64.lld 2>/dev/null)),$(lastword $(sort $(wildcard /usr/lib/llvm-*/bin/ld64.lld))),$(lastword $(sort $(wildcard /usr/bin/ld64.lld-*))),ld64.lld)

ifeq ($(LUNA_OS_NAME),Linux)
IOS_OBJ = $(BUILD_DIR)/ios_macho.o $(BUILD_DIR)/ios_host.o $(BUILD_DIR)/ios_objc.o $(BUILD_DIR)/ios_foundation.o $(BUILD_DIR)/ios_cxx.o $(BUILD_DIR)/ios_uikit.o $(BUILD_DIR)/ios_gles1.o $(BUILD_DIR)/ios_gles.o $(BUILD_DIR)/ios_audio.o $(BUILD_DIR)/ios_metal_gl.o
IOS_LIBS ?= $(shell pkg-config --libs libplist-2.0 glib-2.0)
IOS_CPPFLAGS ?= $(shell pkg-config --cflags libplist-2.0 glib-2.0)
$(BUILD_DIR)/ios_libcpp64.inc: src/ios_libcpp64.c | $(BUILD_DIR)
	clang --target=arm64-apple-ios10.0 -std=c11 -ffreestanding -O2 -c $< -o $(BUILD_DIR)/ios_libcpp64.o
	$(LD64_LLD) -arch arm64 -platform_version ios 10.0 10.0 -dylib -install_name /usr/lib/libc++.1.dylib $(BUILD_DIR)/ios_libcpp64.o -o $(BUILD_DIR)/ios_libcpp64.dylib
	od -An -v -tu1 $(BUILD_DIR)/ios_libcpp64.dylib | awk '{for (i=1; i<=NF; i++) printf "%s,", $$i; print ""}' > $@.tmp
	mv $@.tmp $@
$(BUILD_DIR)/ios_macho.o: override CPPFLAGS += -I$(BUILD_DIR)
$(BUILD_DIR)/ios_macho.o: src/ios_macho.c src/lunaria_file.h src/lunaria_os.h $(BUILD_DIR)/ios_libcpp64.inc | $(BUILD_DIR)
	$(CC) $(CFLAGS) $(CPPFLAGS) $(IOS_PLIST_COMPAT_FLAGS) $(IOS_CPPFLAGS) -c $< -o $@
$(BUILD_DIR)/ios_host.o: src/ios_host.c src/lunaria_os.h src/ios_host.h | $(BUILD_DIR)
	$(CC) $(CFLAGS) $(CPPFLAGS) -c $< -o $@
$(BUILD_DIR)/ios_objc.o: src/ios_objc.c src/ios_objc.h | $(BUILD_DIR)
	$(CC) $(CFLAGS) $(CPPFLAGS) -c $< -o $@
# Probe the target headers, including when pkg-config uses a cross sysroot.
# libplist before 2.3 (Ubuntu 22.04 has 2.2.0) lacks plist_mem_free, PLIST_INT, ...;
# src/ios_host.h maps the 2.3 calls onto it.
IOS_PLIST_COMPAT_FLAGS = $(shell printf '%s\n' '#include <plist/plist.h>' 'void probe(void) { (void)plist_mem_free; (void)plist_read_from_file; }' | $(CC) $(CFLAGS) $(CPPFLAGS) $(IOS_CPPFLAGS) -x c -fsyntax-only - >/dev/null 2>&1 || echo -DLUNARIA_LEGACY_PLIST)
IOS_PLIST_DATE_FLAGS = $(shell printf '%s\n' '#include <plist/plist.h>' 'void probe(void) { (void)plist_new_unix_date; (void)plist_get_unix_date_val; }' | $(CC) $(CFLAGS) $(CPPFLAGS) $(IOS_CPPFLAGS) -x c -fsyntax-only - >/dev/null 2>&1 || echo -DLUNARIA_LEGACY_PLIST_DATE)

$(BUILD_DIR)/ios_foundation.o: src/ios_foundation.c src/luna_unicode.h src/ios_host.h src/lunaria_os.h src/ios_objc.h | $(BUILD_DIR)
	$(CC) $(CFLAGS) $(CPPFLAGS) $(IOS_PLIST_DATE_FLAGS) $(IOS_PLIST_COMPAT_FLAGS) $(IOS_CPPFLAGS) -c $< -o $@
$(BUILD_DIR)/ios_audio.o: src/ios_audio.c src/ios_host.h src/thirdparty/cats_mpeg_audio.h | $(BUILD_DIR)
	$(CC) $(CFLAGS) $(CPPFLAGS) -c $< -o $@
$(BUILD_DIR)/ios_gles1.o: src/ios_gles1.c src/ios_host.h src/ios_metal.h | $(BUILD_DIR)
	$(CC) $(CFLAGS) $(CPPFLAGS) -c $< -o $@
$(BUILD_DIR)/ios_gles.o: src/ios_gles.c src/luna_boot.h src/ios_gles_table.h src/ios_host.h | $(BUILD_DIR)
	$(CC) $(CFLAGS) $(CPPFLAGS) -c $< -o $@
$(BUILD_DIR)/ios_uikit.o: src/ios_uikit.c src/ios_host.h src/ios_objc.h | $(BUILD_DIR)
	$(CC) $(CFLAGS) $(CPPFLAGS) $(IOS_PLIST_DATE_FLAGS) $(IOS_PLIST_COMPAT_FLAGS) $(IOS_CPPFLAGS) -c $< -o $@
$(BUILD_DIR)/ios_cxx.o: src/ios_cxx.c src/ios_host.h | $(BUILD_DIR)
	$(CC) $(CFLAGS) $(CPPFLAGS) -c $< -o $@
$(BUILD_DIR)/ios_metal_gl.o: src/ios_metal_gl.c src/luna_boot.h src/lunaria_os.h src/ios_metal.h | $(BUILD_DIR)
	$(CC) $(CFLAGS) $(CPPFLAGS) -c $< -o $@
$(BUILD_DIR)/ios_macho.o: src/ios_metal.h
$(BUILD_DIR)/ios_host.o: src/ios_objc.h
$(BUILD_DIR)/ios_macho.o: src/ios_host.h src/ios_objc.h
$(BUILD_DIR)/loader.o $(BUILD_DIR)/luna_boot.o: override CPPFLAGS += -DLUNARIA_IOS

# Host Metal runs inside the ARM64 iOS guest: a dylib built with clang and ld64.lld, which dyld
# inserts (DYLD_INSERT_LIBRARIES) into the app and which replaces the system's Metal device.
IOS_METAL = syslib-ios/arm64/usr/lib/libMetalHost.dylib
$(IOS_METAL): src/ios_metal.c src/ios_metal.h | $(BUILD_DIR)
	-@mkdir -p $(dir $@)
	-clang --target=arm64-apple-ios10.0 -ffreestanding -nostdinc -isystem $$(clang -print-resource-dir)/include -O2 -Wall -Wextra -c $< -o $(BUILD_DIR)/ios_metal_guest.o
	-printf -- '--- !tapi-tbd\ntbd-version: 4\ntargets: [ arm64-ios ]\ninstall-name: /System/Library/Frameworks/Metal.framework/Metal\ncurrent-version: 1\nexports:\n  - targets: [ arm64-ios ]\n    symbols: [ _MTLCreateSystemDefaultDevice ]\n...\n' > $(BUILD_DIR)/Metal.tbd
	-$(LD64_LLD) -arch arm64 -platform_version ios 10.0 10.0 -dylib -undefined dynamic_lookup -install_name /usr/lib/libMetalHost.dylib $(BUILD_DIR)/ios_metal_guest.o $(BUILD_DIR)/Metal.tbd -o $@
host-all: $(IOS_METAL)
endif
LUNARIA_OBJECTS = $(IOS_OBJ) $(BUILD_DIR)/apk.o $(BUILD_DIR)/loader.o $(BUILD_DIR)/arm_exec.o $(BUILD_DIR)/luna_vulkan.o $(BUILD_DIR)/luna_media_codec.o $(BUILD_DIR)/luna_qfkey.o $(BUILD_DIR)/binary128.o $(BUILD_DIR)/linker64.o $(BUILD_DIR)/arm.o $(BUILD_DIR)/luna_host.o $(LUNA_OS_OBJ)
ifneq (,$(filter src/lunaria_windows.c,$(LUNA_OS_SRC)))
WINDOWS_STUBS = ANDROID LOG OPENSLES MEDIANDK
WINDOWS_STUB_OBJECTS = $(addprefix $(BUILD_DIR)/stub_,$(addsuffix .o,$(WINDOWS_STUBS)))
$(BUILD_DIR)/stub_ANDROID.o: src/lib/inc/android.c
$(BUILD_DIR)/stub_LOG.o: src/lib/inc/log.c src/lib/inc/log_assert.h
$(BUILD_DIR)/stub_OPENSLES.o: src/lib/inc/opensles.c
$(BUILD_DIR)/stub_MEDIANDK.o: src/lib/inc/mediandk.c
# The exe links the real AMediaFormat implementation; the stub's no-op
# copies would collide with it (and LTO would flag the return types).
$(BUILD_DIR)/stub_MEDIANDK.o: src/lib/stub.c | $(BUILD_DIR)
	$(CC) $(CFLAGS) $(CPPFLAGS) -Isrc/lib -DLUNARIA_STUB_MEDIANDK \
	    -DLUNARIA_MEDIA_FORMAT_HOST -c src/lib/stub.c -o $@
$(WINDOWS_STUB_OBJECTS): src/linker/linker_debug.h src/lunaria_os.h
$(BUILD_DIR)/stub_%.o: src/lib/stub.c | $(BUILD_DIR)
	$(CC) $(CFLAGS) $(CPPFLAGS) -Isrc/lib -DLUNARIA_STUB_$* -c src/lib/stub.c -o $@
# Per-file objects instead of `$(CC) -r`: GNU ld accepts COFF relocatable
# output, but llvm-mingw links with lld, which errors on `-r`.
WINDOWS_DL_SRC = src/linker/dlfcn.c src/linker/linker.c
WINDOWS_DL_OBJS = $(patsubst src/linker/%.c,$(BUILD_DIR)/wdl_%.o,$(WINDOWS_DL_SRC))
$(BUILD_DIR)/wdl_%.o: src/linker/%.c src/linker/linker.h src/lunaria_os.h | $(BUILD_DIR)
	$(CC) $(CFLAGS) $(CPPFLAGS) -D_GNU_SOURCE -DLINKER_DEBUG=1 -DRUNTIMEPATH='"runtime"' \
	    -Wno-pedantic -Wno-pointer-to-int-cast -Wno-int-to-pointer-cast -Wno-incompatible-pointer-types \
	    -c $< -o $@
WINDOWS_JVM_SRC = src/jvm/jvm.c src/jvm/jni_stubs.c src/jvm/packages.c $(DVM_SRC) src/lunaria_vpn_windows.c
WINDOWS_JVM_UI = $(BUILD_DIR)/luna_overlay.o $(BUILD_DIR)/luna_boot.o $(BUILD_DIR)/luna_ime.o $(BUILD_DIR)/luna_compositor.o $(BUILD_DIR)/luna_input.o
WINDOWS_JVM_OBJS = $(foreach s,$(WINDOWS_JVM_SRC),$(BUILD_DIR)/wj_$(subst /,_,$(patsubst %.c,%.o,$(s))))
define WINDOWS_JVM_COMPILE
$(BUILD_DIR)/wj_$(subst /,_,$(patsubst %.c,%.o,$(1))): $(1) $$(DVM_HDR) src/jvm/jvm.h src/jvm/jni.h | $$(BUILD_DIR)
	$$(CC) $$(CFLAGS) $$(CPPFLAGS) -D_GNU_SOURCE -Wno-pedantic -c $(1) -o $$@
endef
$(foreach s,$(WINDOWS_JVM_SRC),$(eval $(call WINDOWS_JVM_COMPILE,$(s))))
$(BUILD_DIR)/wj_src_luna_process_ipc.o: src/lunaria_os.h
HOST_DL_LIBS = $(WINDOWS_DL_OBJS)
HOST_JVM_LIB = $(WINDOWS_JVM_OBJS) $(WINDOWS_JVM_UI)
$(HOST_EXPORT): scripts/windows-exports.sh $(LUNARIA_OBJECTS) $(HOST_DL_LIBS) $(HOST_JVM_LIB) $(WINDOWS_STUB_OBJECTS)
	sh scripts/windows-exports.sh "$(HOST_NM)" "$@" $(LUNARIA_OBJECTS) $(HOST_DL_LIBS) $(HOST_JVM_LIB) $(WINDOWS_STUB_OBJECTS)
$(LUNARIA_BIN): $(HOST_EXPORT) $(HOST_DL_LIBS) $(HOST_JVM_LIB) $(WINDOWS_STUB_OBJECTS)
endif

$(LUNARIA_BIN): $(LUNARIA_OBJECTS) $(HOST_LINK_ALIASES) $(libs)
	$(CXX) -std=c++20 $(WINDOWS_CRT_FLAGS) $(WINDOWS_ENTRY_FLAGS) $(OPTFLAGS) $(HOST_EXPORT) \
	    $(SANITIZE) \
	    $(LUNARIA_LIBDIRS) $(HOST_RPATH) $(LDFLAGS) \
	    $(IOS_OBJ) $(IOS_LIBS) $(BUILD_DIR)/apk.o $(BUILD_DIR)/loader.o $(BUILD_DIR)/arm_exec.o $(BUILD_DIR)/luna_vulkan.o $(BUILD_DIR)/luna_media_codec.o $(BUILD_DIR)/luna_qfkey.o $(BUILD_DIR)/binary128.o $(BUILD_DIR)/linker64.o $(BUILD_DIR)/arm.o $(BUILD_DIR)/luna_host.o $(LUNA_OS_OBJ) \
	    $(DYNARMIC_LIBS) \
	    $(WINDOWS_STUB_OBJECTS) \
	    $(HOST_DL_LIBS) -lpthread $(HOST_JVM_LIB) \
	    $(HOST_WINDOW_LIBS) $(HOST_GL_LIBS) $(HOST_Z_LIBS) $(HOST_CRYPTO_LIBS) $(HOST_CHARSET_LIBS) \
	    $(HOST_AUDIO_LIBS) $(HOST_NATIVE_LIBS) -o $@

install-bin: $(bins)
	install -Dm755 $(bins) -t "$(DESTDIR)$(PREFIX)$(BINDIR)"

install-lib: $(libs)
	install -Dm755 $(libs) -t "$(DESTDIR)$(PREFIX)$(LIBDIR)$(RUNTIMEDIR)"

install: install-bin install-lib

$(BUILD_DIR):
	mkdir -p $@

# The self-contained WebView engine (LUNARIA_WEB_ENGINE=luna).  An
# independent project: it builds and runs on its own, see luna-browser/README.
luna-browser:
	$(MAKE) -C luna-browser LUNA_UI=$(abspath $(LUNA_UI_DIR))

luna-browser-test: luna-browser test/test_webview_cdp_host
	./test/test_webview_cdp_host luna-browser/luna-browser $${TMPDIR:-/tmp}/lunaria-luna-browser-test

clean:
	$(RM) $(bins) $(LUNARIA_OBJECTS) $(BUILD_DIR)/luna_overlay.o $(BUILD_DIR)/luna_boot.o libdl.so libpthread.so
	@# runtime/framework-res is downloaded (scripts/install-framework.sh), not built: keep it.
	@if [ -d runtime ]; then find runtime -mindepth 1 -maxdepth 1 ! -name framework-res -exec $(RM) -r {} +; fi
	$(RM) test/test_unity test/test_dvm test/dvm_test.dex test/test_regex test/test_http_chunked test/test_charset test/test_vulkan_bridge
	$(RM) test/test_audio_clock test/test_pcm_queue test/test_boot_card test/test_keymap test/test_motion_event test/libkeymapguest.so test/libkeymapndk.so test/libslqueuetest.so
	$(RM) test/libabitest64.so test/libabitest32.so test/abi_test_values.h
	$(RM) test/test_gl_host_identity
	$(RM) test/abi_pkg/classes.dex

# Fast deterministic checks; the guest synchronization matrix stays explicit
# because it starts the emulator repeatedly and needs a working host display.
.PHONY: test test-host test-sync unity-reflection-test native-i386-test
test:
	$(MAKE) test-host

HOST_ELF_REGRESSION = $(if $(filter Darwin,$(LUNA_OS_NAME)),,host-elf-test)
test-host:
	$(MAKE) message-pattern-test
	$(MAKE) app-sdk-test
	$(MAKE) apk-launcher-test gl-texture-bindings-test unity-reflection-test host-memory-test host-file-test host-socket-test host-timer-test host-pattern-test des-cbc-test utf16-compare-test csv-field-test scan-bytes-test $(HOST_ELF_REGRESSION) elf-needed-test svc-history-test run-queue-test deadline-heap-test heap-core-test pixels-test charset-test unicode-test regex-test dex-reader-test dvm-test pcm-queue-test $(if $(filter Linux,$(LUNA_OS_NAME)),ios-mixer-test ios-layout-test ios-msl-test ios-gl-thread-test ios-texture-test compositor-pixels-test) webview-cdp-test file-read-cache-test

test-sync:
	@set -e; for target in sleep-test futex-test mutex-test mutex-wake-test cond-timeout-test timerfd-test guest-signal-test thread-start-test lock-test gil-test sched-test sched-fair-test primary-mutex-test icache-sync-test atfork-test; do \
	    $(MAKE) $$target; \
	done

# This test checks ReflectionHelper argument forwarding and returned handles;
# keep it, but use standard C varargs and discard unrelated JVM functions.
ifeq ($(LUNA_OS_NAME),Darwin)
UNITY_TEST_GC = -Wl,-dead_strip
else
UNITY_TEST_GC = -Wl,--gc-sections
endif
test/test_unity: test/test_unity.c src/jvm/jni_stubs.c src/jvm/jvm.h src/jvm/jni.h
	$(CC) -std=c11 -g -Isrc -D_GNU_SOURCE -ffunction-sections -fdata-sections \
	    test/test_unity.c src/jvm/jni_stubs.c $(UNITY_TEST_GC) -o $@

.PHONY: screen-orientation-test
screen-orientation-test: test/screen_orientation_test.c src/jvm/jvm.h | $(BUILD_DIR)
	$(CC) -std=c11 -Wall -Wextra -Werror -Isrc test/screen_orientation_test.c -o $(BUILD_DIR)/screen_orientation_test
	$(BUILD_DIR)/screen_orientation_test
.PHONY: app-sdk-test
app-sdk-test: test/app_sdk_test.c src/jvm/jni_stubs.c src/jvm/jvm.h | $(BUILD_DIR)
	$(CC) -std=c11 -Isrc -D_GNU_SOURCE -ffunction-sections -fdata-sections \
	    test/app_sdk_test.c src/jvm/jni_stubs.c $(UNITY_TEST_GC) -o $(BUILD_DIR)/app_sdk_test
	$(BUILD_DIR)/app_sdk_test

unity-reflection-test: test/test_unity
	./test/test_unity

# The native i386 loader is meaningful only with a Linux i386 Lunaria binary.
# A different host must fail this explicit target rather than report a skip
# as a passing regression check.
native-i386-test: $(LUNARIA_BIN)
	@test "$(LUNA_OS_NAME)" = Linux && file ./$(LUNARIA_BIN) | grep -Eq 'ELF 32-bit.*(Intel 80386|Intel i386)' || { echo 'native-i386-test requires a Linux i386 Lunaria build' >&2; exit 1; }
	nasm -f elf32 test/hello_jni_i386.asm -o $(BUILD_DIR)/hello_jni_i386.o
	ld -m elf_i386 -shared --hash-style=sysv -o $(BUILD_DIR)/hello_jni_i386.so $(BUILD_DIR)/hello_jni_i386.o
	@./$(LUNARIA_BIN) $(BUILD_DIR)/hello_jni_i386.so > $(BUILD_DIR)/native-i386.log 2>&1; \
	grep -q '\[hello_jni\] JNI_OnLoad called!' $(BUILD_DIR)/native-i386.log

# --- Dalvik bytecode emulator ---------------------------------------------
# test/dvm_test.dex is assembled by test/make_dex.py: there is no d8 in this
# tree, and a real APK only exercises the opcodes that app happens to use.
test/dvm_test.dex: test/make_dex.py
	python3 test/make_dex.py $@

# Built with the sanitizers on: the interesting failure mode for an
# interpreter over third-party bytecode is reading outside the mapping, which
# a plain wrong-answer check would not catch.
# Sanitizers are on by default but need libasan at link time; pass
# DVM_TEST_SAN= to build without them where that runtime is not installed.
DVM_TEST_SAN ?= -fsanitize=address,undefined
.PHONY: apk-signers-test
apk-signers-test: $(BUILD_DIR)/test_apk_signers
	$(BUILD_DIR)/test_apk_signers

$(BUILD_DIR)/test_apk_signers: test/apk_signers_test.c test/apk_signers_fixture.h src/dvm/apk_signers.c src/dvm/dvm.h src/lunaria_os.h src/lunaria_file.c src/lunaria_file.h | $(BUILD_DIR)
	$(CC) $(LUNA_TLS_INC) -std=c11 -D_GNU_SOURCE -O1 -g -Wall -Wextra -Isrc $(DVM_TEST_SAN) \
	    test/apk_signers_test.c src/dvm/apk_signers.c src/lunaria_file.c $(HOST_CRYPTO_LIBS) -lpthread -lz -o $@
.PHONY: dex-reader-test
dex-reader-test: $(BUILD_DIR)/test_dex_reader test/dvm_test.dex
	$(BUILD_DIR)/test_dex_reader test/dvm_test.dex

$(BUILD_DIR)/test_dex_reader: test/dex_reader_test.c src/dvm/dex.c src/dvm/dvm.h | $(BUILD_DIR)
	$(CC) -std=c11 -D_GNU_SOURCE -O2 -g -Wall -Wextra -Isrc $(DVM_TEST_SAN) \
	    test/dex_reader_test.c src/dvm/dex.c -o $@

test/test_dvm: test/declared_click_tests.h test/locale_iso_tests.h test/sonic_apk_probe.h test/short_buffer_tests.h test/int_animator_tests.h test/class_initialization_tests.h test/runtime_shutdown_tests.h test/vector_fixture.h test/dvm_test.c test/dvm_host_fixture.c src/jvm/packages.c $(DVM_SRC) $(DVM_HDR) $(LUNA_OS_OBJ) $(BUILD_DIR)/luna_input.o $(BUILD_DIR)/luna_overlay.o $(BUILD_DIR)/luna_boot.o
	$(CC) -std=c11 -g -O1 -Wall -Wextra -Wno-unused-parameter -D_GNU_SOURCE -Isrc \
	    $(CPPFLAGS) $(HOST_TEST_RPATH) \
	    $(DVM_TEST_SAN) \
	    test/dvm_test.c test/dvm_host_fixture.c src/jvm/packages.c $(DVM_SRC:src/dvm/dvm_jni.c=) $(LUNA_OS_OBJ) $(BUILD_DIR)/luna_input.o $(BUILD_DIR)/luna_overlay.o $(BUILD_DIR)/luna_boot.o \
	    -lm $(HOST_WINDOW_LIBS) $(HOST_AUDIO_LIBS) $(HOST_CRYPTO_LIBS) $(HOST_CHARSET_LIBS) $(HOST_Z_LIBS) $(HOST_SYSTEM_DL_LIBS) $(HOST_GL_LIBS) -o $@

.PHONY: runtime-shutdown-test
test/test_dvm: test/pending_intent_tests.h test/choice_format_tests.h test/message_format_tests.h test/xml_namespace_fixture.h test/shortcut_tests.h test/zoned_factory_tests.h test/mac_provider_tests.h
test/test_dvm: test/player_event_tests.h test/player_fixture.h
test/test_dvm: test/videoview_tests.h test/video_fixture.h
test/test_dvm: test/touch_transform_tests.h
test/test_dvm: test/traversal_frame_tests.h
test/test_dvm: test/view_capture_cache_tests.h
test/test_dvm: test/constraint_measure_apk_probe.h
test/test_dvm: test/framework_touch_tests.h
test/test_dvm: test/secure_random_provider_tests.h
test/test_dvm: test/charset_encoder_tests.h
test/test_dvm: test/jobinfo_tests.h
test/test_dvm: test/scheduled_executor_tests.h test/alarm_tests.h test/location_tests.h test/network_policy_tests.h test/network_policy_fixture.h
test/test_dvm: test/progress_bar_tests.h
test/test_dvm: test/media_caps_tests.h
test/test_dvm: test/codec_state_tests.h
test/test_dvm: test/codec_async_tests.h
test/test_dvm: test/media3_async_probe.h
test/test_dvm: test/crypto_info_tests.h
test/test_dvm: test/nio_file_tests.h test/nio_apk_probe.h
test/test_dvm: test/priority_queue_tests.h
test/test_dvm: test/frame_render_tests.h
test/test_dvm: test/surface_texture_tests.h
runtime-shutdown-test: test/test_dvm
	@set -e; for mode in 0 1 2 3 4 5 6 7 8; do \
	    timeout -k 2s 15s ./test/test_dvm test/dvm_test.dex --runtime-shutdown=$$mode; \
	done

.PHONY: color-blend-test
color-blend-test: test/color_blend_test.c src/dvm/dvm_lib.h
	@mkdir -p $(BUILD_DIR)
	$(CC) -std=c11 -O1 -g $(DVM_TEST_SAN) -Isrc test/color_blend_test.c -lm -o $(BUILD_DIR)/color_blend_test
	$(BUILD_DIR)/color_blend_test

.PHONY: message-pattern-test
message-pattern-test: test/test_dvm
	./test/test_dvm --message-pattern-test

# Pass a real classes.dex as DVM_DEX to also run every method in it.
DVM_DEX ?=
# The boot card, rendered headlessly so it can be looked at without waiting
# through a real title's boot.
# luna_ime.o comes along because the overlay presents through it: the input
# method is part of the surface now, not a separate layer.
test/test_boot_card: test/boot_card_test.c src/apkpure.c src/dvm/dvm_net.c src/luna_unicode.c $(DVM_HDR) $(LUNA_OS_OBJ) $(BUILD_DIR)/luna_input.o $(BUILD_DIR)/luna_overlay.o $(BUILD_DIR)/luna_boot.o $(BUILD_DIR)/luna_ime.o $(BUILD_DIR)/luna_qfkey.o \
                     src/luna_boot.h
	$(CC) -std=c11 -O2 -g $(CPPFLAGS) -D_GNU_SOURCE $(HOST_TEST_RPATH) \
	    test/boot_card_test.c src/apkpure.c src/dvm/dvm_net.c src/luna_unicode.c $(LUNA_OS_OBJ) $(BUILD_DIR)/luna_input.o $(BUILD_DIR)/luna_overlay.o $(BUILD_DIR)/luna_boot.o $(BUILD_DIR)/luna_ime.o $(BUILD_DIR)/luna_qfkey.o \
	    $(HOST_GL_LIBS) $(HOST_WINDOW_LIBS) $(HOST_AUDIO_LIBS) $(HOST_CRYPTO_LIBS) $(HOST_SYSTEM_DL_LIBS) $(HOST_Z_LIBS) -lm -o $@

boot-card-test: test/test_boot_card
	mkdir -p /tmp/lunaria-boot
	./test/test_boot_card 18 /tmp/lunaria-boot

.PHONY: profile-menu-test
.PHONY: window-input-test
window-input-test: test/test_boot_card
	./test/test_boot_card --window-input-test

profile-menu-test: test/test_boot_card
	./test/test_boot_card --profile-menu-test

.PHONY: google-service-help-test
google-service-help-test: test/test_boot_card
	./test/test_boot_card --google-service-help-test

.PHONY: google-services-menu-test google-services-test
google-services-menu-test: test/test_boot_card
	./test/test_boot_card --google-menu-test

$(BUILD_DIR)/test_google_services: test/google_services_test.c src/apk.c src/lunaria_file.c src/lunaria_file.h src/lunaria_os.h src/luna_boot.h | $(BUILD_DIR)
	$(CC) -std=c11 -D_GNU_SOURCE -O1 -g -Wall -Wextra -Wno-unused-function \
	    -ffunction-sections -fdata-sections $(CPPFLAGS) \
	    test/google_services_test.c src/lunaria_file.c $(UNITY_TEST_GC) -lpthread -o $@

google-services-test: $(BUILD_DIR)/test_google_services
	$(BUILD_DIR)/test_google_services

test/test_dvm: test/google_environment_tests.h
.PHONY: google-environment-test
google-environment-test: test/test_dvm
	./test/test_dvm --google-environment-test

.PHONY: file-transfer-test
file-transfer-test: test/test_dvm
	./test/test_dvm --file-transfer-test

surface-window-test: test/test_boot_card
	./test/test_boot_card --surface-test

test/test_regex: test/regex_test.c src/dvm/regex.c src/dvm/dvm_lib.h
	$(CC) $(CFLAGS) $(CPPFLAGS) -Isrc/dvm -o $@ test/regex_test.c src/dvm/regex.c -lpthread

# The Vulkan bridge driven the way a guest drives it, through its host-call
# handlers (needs a host Vulkan driver; lavapipe is enough).  Exit 77 = skip.
test/test_vulkan_bridge: test/vulkan_bridge_test.c src/luna_vulkan.c src/luna_vulkan_cmds.h src/arm_exec.h src/luna_boot.h src/luna_qfkey.h
	$(CC) -std=c11 $(OPTFLAGS) $(CPPFLAGS) $(HOST_TEST_RPATH) -D_GNU_SOURCE -Isrc -o $@ test/vulkan_bridge_test.c src/luna_vulkan.c $(HOST_SYSTEM_DL_LIBS) -lpthread

$(BUILD_DIR)/vulkan_queue_test: test/vulkan_queue_test.c src/luna_vulkan.c src/luna_vulkan_cmds.h src/arm_exec.h | $(BUILD_DIR)
	$(CC) -std=c11 $(OPTFLAGS) -D_GNU_SOURCE -ffunction-sections -fdata-sections -Isrc $< $(UNITY_TEST_GC) -lpthread -o $@

vulkan-test: test/test_vulkan_bridge $(BUILD_DIR)/vulkan_queue_test
	$(BUILD_DIR)/vulkan_queue_test
	./test/test_vulkan_bridge --disabled
	./test/test_vulkan_bridge

test/test_charset: test/charset_test.c src/dvm/charset.c src/dvm/dvm_lib.h
	$(CC) -std=c11 -g -Wall -Wextra -D_GNU_SOURCE -Isrc $(CPPFLAGS) -o $@ \
	    test/charset_test.c src/dvm/charset.c $(HOST_CHARSET_LIBS)

# java.nio.charset on its own: decoding and encoding with a device's
# replacement rules, and the streaming decoder InputStreamReader uses.
charset-test: test/test_charset
	./test/test_charset

# The java.util.regex engine on its own: it depends on nothing from the VM, so
# its behaviour can be checked without booting one.
regex-test: test/test_regex
	./test/test_regex

dvm-test: test/test_dvm test/dvm_test.dex $(OPENH264_SO)
	LUNARIA_OPENH264="$${LUNARIA_OPENH264:-$(abspath $(OPENH264_SO))}" ./test/test_dvm test/dvm_test.dex $(DVM_DEX)

.PHONY: platform-service-test
.PHONY: tver-regression-test
tver-regression-test: test/test_dvm
	./test/test_dvm --tver-regression-test

platform-service-test: test/test_dvm
	./test/test_dvm --platform-service-test

.PHONY: packed-position-test
packed-position-test: test/test_dvm
	./test/test_dvm --packed-position-test

.PHONY: charset-buffer-test
test/test_dvm: test/charset_buffer_tests.h
charset-buffer-test: test/test_dvm
	./test/test_dvm --charset-buffer-test

test/libjnicharset.so: test/jni_charset_buffer_test.c
	$(ABI64_CC) -std=c11 -o $@ $<
test/libjnicharset-arm32.so: test/jni_charset_buffer_test.c
	$(ABI32_HFBARE_CC) -std=c11 -o $@ $<
$(BUILD_DIR)/charset-buffer-pkg/classes.dex: test/dvm_test.dex
	mkdir -p $(BUILD_DIR)/charset-buffer-pkg
	cp $< $@
.PHONY: jni-charset-buffer-test
jni-charset-buffer-test: lunaria test/libjnicharset.so test/libjnicharset-arm32.so $(BUILD_DIR)/charset-buffer-pkg/classes.dex
	@rc=0; for abi in arm64 arm32; do \
	    lib=test/libjnicharset.so; test "$$abi" != arm32 || lib=test/libjnicharset-arm32.so; \
	    timeout -k 2s 120s env ANDROID_PACKAGE_CODE_PATH="$(BUILD_DIR)/charset-buffer-pkg" \
	        ./lunaria $$lib > $(BUILD_DIR)/jnicharset-$$abi.log 2>&1; \
	    grep jnicharset $(BUILD_DIR)/jnicharset-$$abi.log; \
	    grep -q 'RESULT PASS' $(BUILD_DIR)/jnicharset-$$abi.log && \
	        ! grep -q 'RESULT FAIL' $(BUILD_DIR)/jnicharset-$$abi.log || rc=1; \
	done; exit $$rc

.PHONY: rsa-key-spec-test
rsa-key-spec-test: test/test_dvm
	./test/test_dvm --rsa-key-spec-test

.PHONY: image-queue-test
$(BUILD_DIR)/image_queue_test: test/image_queue_test.c src/dvm/dvm_media.c src/dvm/dvm_media.h | $(BUILD_DIR)
	$(CC) -std=c11 -g -O1 -Wall -Wextra -Werror $(CPPFLAGS) \
	    -ffunction-sections -fdata-sections -Wl,--gc-sections -D_GNU_SOURCE \
	    -fsanitize=address,undefined test/image_queue_test.c src/dvm/dvm_media.c -pthread -lm -o $@

image-queue-test: $(BUILD_DIR)/image_queue_test
	$(BUILD_DIR)/image_queue_test

.PHONY: decoder-image-queue-test
$(BUILD_DIR)/media_image_queue_test: test/media_image_queue_test.c test/video_fixture.h src/dvm/dvm_media.c src/dvm/dvm_media.h src/luna_media_codec.h | $(BUILD_DIR)
	$(CC) -std=c11 -g -O1 -Wall -Wextra -Werror $(CPPFLAGS) -D_GNU_SOURCE \
	    -ffunction-sections -fdata-sections -Wl,--gc-sections -fsanitize=address,undefined \
	    test/media_image_queue_test.c src/dvm/dvm_media.c -pthread -ldl -lm -o $@

decoder-image-queue-test: $(BUILD_DIR)/media_image_queue_test
	$(BUILD_DIR)/media_image_queue_test

.PHONY: native-surface-queue-test
native-surface-queue-test: test/test_dvm
	./test/test_dvm --native-surface-queue-test

.PHONY: overlay-image-source-test
$(BUILD_DIR)/overlay_image_source_test: test/overlay_image_source_test.c src/luna_overlay.c src/luna_boot.h | $(BUILD_DIR)
	$(CC) -std=c11 -D_GNU_SOURCE -O0 -g $(CPPFLAGS) -Isrc -Isrc/luna-ui \
	    -ffunction-sections -fdata-sections $(DVM_TEST_SAN) \
	    test/overlay_image_source_test.c -Wl,--gc-sections -pthread -lm -o $@

overlay-image-source-test: $(BUILD_DIR)/overlay_image_source_test
	$(BUILD_DIR)/overlay_image_source_test

test/test_http_chunked: test/http_chunked_test.c src/dvm/dvm_net.c src/dvm/dvm_net.h src/lunaria_os.h $(BUILD_DIR)/luna_host.o
	$(CC) $(LUNA_TLS_INC) -std=c11 -O2 -g -Wall -Wextra -D_GNU_SOURCE -Isrc \
	    test/http_chunked_test.c src/dvm/dvm_net.c $(BUILD_DIR)/luna_host.o \
	    $(HOST_GL_LIBS) $(HOST_CRYPTO_LIBS) -lpthread -o $@

http-chunked-test: test/test_http_chunked
	./test/test_http_chunked

.PHONY: tls-socket-test
test/test_tls_socket: test/tls_socket_test.c src/dvm/dvm_net.c src/dvm/dvm_net.h src/lunaria_os.h $(LUNA_OS_OBJ) $(BUILD_DIR)/luna_host.o
	$(CC) -std=c11 -O1 -g -Wall -Wextra -D_GNU_SOURCE $(CPPFLAGS) -Isrc \
	    -fsanitize=address,undefined test/tls_socket_test.c src/dvm/dvm_net.c $(LUNA_OS_OBJ) $(BUILD_DIR)/luna_host.o \
	    $(HOST_WINDOW_LIBS) $(HOST_AUDIO_LIBS) $(HOST_GL_LIBS) $(HOST_CRYPTO_LIBS) -lpthread -o $@

tls-socket-test: test/test_tls_socket
	./test/test_tls_socket

$(BUILD_DIR)/test_network_switch: test/network_switch_test.c src/dvm/dvm_net.c src/dvm/dvm_net.h src/lunaria_os.h $(LUNA_OS_OBJ)
	$(CC) -std=c11 -O2 -g -Wall -Wextra -D_GNU_SOURCE $(CPPFLAGS) \
	    test/network_switch_test.c src/dvm/dvm_net.c $(LUNA_OS_OBJ) \
	    $(HOST_WINDOW_LIBS) $(HOST_AUDIO_LIBS) $(HOST_CRYPTO_LIBS) -lpthread -o $@
.PHONY: network-switch-test
network-switch-test: $(BUILD_DIR)/test_network_switch
	$(BUILD_DIR)/test_network_switch
	LUNARIA_NET=0 $(BUILD_DIR)/test_network_switch

# Guest-side socket exercise: an AArch64 .so with no libc, talking to a local
# HTTP server through the emulator's socket SVCs (see test/net_test.c).
# Needs clang with the aarch64 target and lld; both come with the clang
# package listed in the prerequisites.
test/libdivtest.so: test/div_test.c
	clang -target aarch64-linux-gnu -fPIC -shared -nostdlib -O1 -fno-builtin -fuse-ld=lld \
	    -Wl,--unresolved-symbols=ignore-all -o $@ $<

test/libdivtest32.so: test/div_test.c
	clang -target armv7-linux-gnueabi -fPIC -shared -nostdlib -O1 -fno-builtin -fuse-ld=lld \
	    -Wl,--unresolved-symbols=ignore-all -o $@ $<

$(BUILD_DIR)/vector_shift64.so: test/vector_shift_test.c | $(BUILD_DIR)
	$(ABI64_CC) -O2 -o $@ $<
.PHONY: vector-shift-test
vector-shift-test: lunaria $(BUILD_DIR)/vector_shift64.so
	@LD_LIBRARY_PATH="$(CURDIR):$(CURDIR)/runtime" ./lunaria $(BUILD_DIR)/vector_shift64.so 2>&1 | grep vshift | tee $(BUILD_DIR)/vector_shift.out; \
	grep -q 'RESULT PASS' $(BUILD_DIR)/vector_shift.out

$(BUILD_DIR)/printf_chk64.so: test/printf_chk_test.c | $(BUILD_DIR)
	$(ABI64_CC) -O2 -o $@ $<
.PHONY: printf-chk-test
printf-chk-test: lunaria $(BUILD_DIR)/printf_chk64.so
	@LD_LIBRARY_PATH="$(CURDIR):$(CURDIR)/runtime" ./lunaria $(BUILD_DIR)/printf_chk64.so 2>&1 | grep printfchk | tee $(BUILD_DIR)/printf_chk.out; \
	grep -q 'RESULT PASS' $(BUILD_DIR)/printf_chk.out

.PHONY: div-test
div-test: lunaria test/libdivtest.so test/libdivtest32.so
	@rc=0; for so in test/libdivtest.so test/libdivtest32.so; do \
	    LD_LIBRARY_PATH="$(CURDIR):$(CURDIR)/runtime" ./lunaria $$so > .divtest.out 2>&1; \
	    grep 'divtest' .divtest.out; \
	    grep -q 'RESULT PASS' .divtest.out && ! grep -q 'RESULT FAIL' .divtest.out || rc=1; \
	 done; exit $$rc

test/libglversiontest.so: test/gl_version_test.c
	clang -target aarch64-linux-gnu -fPIC -shared -nostdlib -O1 -fuse-ld=lld \
	    -Wl,--unresolved-symbols=ignore-all -Wl,-soname,libglversiontest.so \
	    -o $@ $<

test/test_gl_host_identity: test/gl_host_identity.c
	$(CC) -std=c11 -O2 -Wall -Wextra $< -lEGL -lGLESv2 -o $@

.PHONY: gl-texture-bindings-test
gl-texture-bindings-test: test/gl_texture_bindings_test.c src/luna_util.h | $(BUILD_DIR)
	$(CC) -std=c11 -O2 -Wall -Wextra -Werror -Isrc $< -o $(BUILD_DIR)/gl_texture_bindings_test
	$(BUILD_DIR)/gl_texture_bindings_test

.PHONY: gl-version-test
.PHONY: gl-fragment-output-test
$(BUILD_DIR)/gl_fragment_output_test: test/gl_fragment_output_test.c | $(BUILD_DIR)
	$(CC) -std=c11 -Wall -Wextra -Werror $(CPPFLAGS) $(HOST_TEST_RPATH) $< $(HOST_GL_LIBS) -o $@
gl-fragment-output-test: $(BUILD_DIR)/gl_fragment_output_test
ifeq ($(LUNA_OS_NAME),Darwin)
	DYLD_LIBRARY_PATH="$(abspath $(MAC_DEPS)/lib)" VK_ICD_FILENAMES="$(abspath $(MAC_DEPS)/lib/moltenvk_icd.json)" $(BUILD_DIR)/gl_fragment_output_test
else
	$(BUILD_DIR)/gl_fragment_output_test
endif
gl-version-test: lunaria test/libglversiontest.so test/test_gl_host_identity
	@LUNARIA_GL_IDENTITY=host LD_LIBRARY_PATH="$(CURDIR):$(CURDIR)/runtime" ./test/test_gl_host_identity ./lunaria test/libglversiontest.so \
	    > .glversiontest.out 2>&1; \
	grep 'glversiontest' .glversiontest.out; \
	grep -q 'RESULT PASS' .glversiontest.out && ! grep -q 'RESULT FAIL' .glversiontest.out && \
	python3 test/gl_identity_check.py .glversiontest.out
	@LUNARIA_GL_IDENTITY=device LD_LIBRARY_PATH="$(CURDIR):$(CURDIR)/runtime" ./lunaria test/libglversiontest.so \
	    > .gldeviceidentity.out 2>&1; \
	grep -q 'RESULT PASS' .gldeviceidentity.out && ! grep -q 'RESULT FAIL' .gldeviceidentity.out && \
	python3 test/gl_identity_check.py .gldeviceidentity.out device

test/libglsrgbtest.so: test/gl_srgb_test.c
	clang -target aarch64-linux-gnu -fPIC -shared -nostdlib -O1 -fuse-ld=lld \
	    -Wl,--unresolved-symbols=ignore-all -Wl,-soname,libglsrgbtest.so \
	    -o $@ $<

.PHONY: gl-srgb-test
gl-srgb-test: lunaria test/libglsrgbtest.so
	@LD_LIBRARY_PATH="$(CURDIR):$(CURDIR)/runtime" ./lunaria test/libglsrgbtest.so \
	    > .glsrgbtest.out 2>&1; \
	grep 'glsrgbtest' .glsrgbtest.out; \
	grep -q 'RESULT PASS' .glsrgbtest.out && ! grep -q 'RESULT FAIL' .glsrgbtest.out

test/libglmaptest.so: test/gl_buffer_mapping_test.c
	clang -target aarch64-linux-gnu -fPIC -shared -nostdlib -O1 -fuse-ld=lld \
	    -Wl,--unresolved-symbols=ignore-all -Wl,-soname,libglmaptest.so \
	    -o $@ $<

.PHONY: gl-uniform-test
test/libgluniform64.so: test/gl_uniform_integer_test.c
	clang -target aarch64-linux-gnu -fPIC -shared -nostdlib -O1 -fuse-ld=lld \
	    -Wl,--unresolved-symbols=ignore-all -o $@ $<

test/libgluniform32.so: test/gl_uniform_integer_test.c
	clang -target armv7a-linux-gnueabihf -mfloat-abi=softfp -fPIC -shared -nostdlib -O1 -fuse-ld=lld \
	    -Wl,--unresolved-symbols=ignore-all -o $@ $<

gl-uniform-test: lunaria test/libgluniform64.so test/libgluniform32.so
	@set -e; for abi in 64 32; do \
	    LD_LIBRARY_PATH="$(CURDIR):$(CURDIR)/runtime" ./lunaria test/libgluniform$$abi.so \
	        > .gluniform$$abi.out 2>&1 || test "$$?" -eq 1; \
	    grep 'gluniformtest' .gluniform$$abi.out; \
	    grep -q 'RESULT PASS' .gluniform$$abi.out; \
	    ! grep -q 'RESULT FAIL' .gluniform$$abi.out; \
	done

.PHONY: gl-matrix-test
test/libglmatrix64.so: test/gl_uniform_matrix_test.c
	clang -target aarch64-linux-gnu -fPIC -shared -nostdlib -O1 -fuse-ld=lld \
	    -Wl,--unresolved-symbols=ignore-all -o $@ $<

test/libglmatrix32.so: test/gl_uniform_matrix_test.c
	clang -target armv7a-linux-gnueabihf -mfloat-abi=softfp -fPIC -shared -nostdlib -O1 -fuse-ld=lld \
	    -Wl,--unresolved-symbols=ignore-all -o $@ $<

gl-matrix-test: lunaria test/libglmatrix64.so test/libglmatrix32.so
	@set -e; for abi in 64 32; do \
	    LD_LIBRARY_PATH="$(CURDIR):$(CURDIR)/runtime" ./lunaria test/libglmatrix$$abi.so \
	        > .glmatrix$$abi.out 2>&1 || test "$$?" -eq 1; \
	    grep 'glmatrixtest' .glmatrix$$abi.out; \
	    grep -q 'RESULT PASS' .glmatrix$$abi.out; \
	    ! grep -q 'RESULT FAIL' .glmatrix$$abi.out; \
	done

gl-map-test: lunaria test/libglmaptest.so
	@LD_LIBRARY_PATH="$(CURDIR):$(CURDIR)/runtime" ./lunaria test/libglmaptest.so \
	    > .glmaptest.out 2>&1; \
	grep 'glmaptest' .glmaptest.out; \
	grep -q 'RESULT PASS' .glmaptest.out && ! grep -q 'RESULT FAIL' .glmaptest.out

test/libnettest.so: test/net_test.c
	clang -target aarch64-linux-gnu -fPIC -shared -nostdlib -O1 -fuse-ld=lld \
	    -Wl,--unresolved-symbols=ignore-all -Wl,-soname,libnettest.so \
	    -o $@ $<

# The loader exits non-zero after JNI_OnLoad because a bare .so has no game
# entry point, so the verdict comes from the test's own RESULT line.
# The CPU-window pixel conversions are ordinary C with no guest side, so they
# are checked on the host, under ASan/UBSan: a format's stride and the widened
# bytes are exactly what ANativeWindow_lock promised the guest.
pixels-test: test/android_pixels_test.c src/luna_boot.h | $(BUILD_DIR)
	@set -e; \
	out=$(BUILD_DIR)/android_pixels_test; \
	flags="-std=c11 -D_GNU_SOURCE -Wall -Wextra -Werror -O1 -g"; \
	if $(CC) $$flags -fsanitize=address,undefined test/android_pixels_test.c \
	       -o $$out 2>/dev/null; then \
	    echo "pixels-test: built with ASan/UBSan"; \
	elif command -v clang >/dev/null && \
	     clang $$flags -fsanitize=address,undefined test/android_pixels_test.c \
	       -o $$out 2>/dev/null; then \
	    echo "pixels-test: built with ASan/UBSan (clang)"; \
	else \
	    echo "pixels-test: no sanitizer runtime, building without"; \
	    $(CC) $$flags test/android_pixels_test.c -o $$out; \
	fi; \
	$$out; echo "pixels-test: PASS"

test/libnettest-arm32.so: test/net_test.c
	$(ABI32_HFBARE_CC) -std=c11 \
	    -Wl,-soname,libnettest-arm32.so -o $@ $<

net-test: lunaria test/libnettest.so test/libnettest-arm32.so | $(BUILD_DIR)
	@python3 test/net_test_server.py & net_test_server_pid=$$!; \
	trap 'kill "$$net_test_server_pid" 2>/dev/null || true' EXIT INT TERM; \
	sleep 1; rc=0; \
	for abi in arm64 arm32; do \
	    lib=test/libnettest.so; test "$$abi" != arm32 || lib=test/libnettest-arm32.so; \
	    output="$(BUILD_DIR)/net-$$abi.log"; \
	    timeout -k 2s 30s env LD_LIBRARY_PATH="$(PWD):$(PWD)/runtime" ./lunaria $$lib > "$$output" 2>&1; \
	    grep -E 'nettest|^\[net\]' "$$output"; \
	    grep -q 'RESULT PASS' "$$output" && ! grep -q 'RESULT FAIL' "$$output" || rc=1; \
	done; exit $$rc

# Guest-side POSIX exercise: regex, scandir (whose filter and comparator are
# guest functions) and process_vm_readv, all through the guest's own struct
# layouts — see test/posix_test.c.  Needs clang with the aarch64 target and
# lld, as net-test does.
test/libposixtest.so: test/posix_test.c
	clang -target aarch64-linux-gnu -fPIC -shared -nostdlib -O1 -fuse-ld=lld \
	    -Wl,--unresolved-symbols=ignore-all -Wl,-soname,libposixtest.so \
	    -o $@ $<

posix-test: lunaria test/libposixtest.so
	@LD_LIBRARY_PATH="$(PWD):$(PWD)/runtime" ./lunaria test/libposixtest.so 2>&1 \
	    | tee .posixtest.out | grep -E 'posixtest|unresolved'; \
	grep -q 'RESULT PASS' .posixtest.out; rc=$$?; rm -f .posixtest.out; exit $$rc

# What the JIT sustains on this host, by instruction shape — the number the
# "is the emulator slow or is the guest busy?" question needs.  See
# test/jit_speed_test.c.
test/libjitspeed.so: test/jit_speed_test.c
	clang -target aarch64-linux-gnu -fPIC -shared -nostdlib -O1 -fuse-ld=lld \
	    -Wl,--unresolved-symbols=ignore-all -Wl,-soname,libjitspeed.so -o $@ $<

test/libllsc.so: test/llsc_test.c
	clang -target aarch64-linux-gnu -fPIC -shared -nostdlib -O1 -fuse-ld=lld \
	    -Wl,--unresolved-symbols=ignore-all -Wl,-soname,libllsc.so -o $@ $<

test/liblibc.so: test/libc_test.c
	clang -target aarch64-linux-gnu -fPIC -shared -nostdlib -O1 -fuse-ld=lld \
	    -Wl,--unresolved-symbols=ignore-all -Wl,-soname,liblibc.so -o $@ $<

libc-test: lunaria test/liblibc.so
	@LD_LIBRARY_PATH="$(PWD):$(PWD)/runtime" ./lunaria test/liblibc.so 2>&1 \
	    | tee .libc.out | grep -E 'libc'; \
	grep -q 'RESULT PASS' .libc.out; rc=$$?; rm -f .libc.out; exit $$rc

llsc-test: lunaria test/libllsc.so
	@LD_LIBRARY_PATH="$(PWD):$(PWD)/runtime" ./lunaria test/libllsc.so 2>&1 \
	    | tee .llsc.out | grep -E 'llsc'; \
	grep -q 'RESULT PASS' .llsc.out; rc=$$?; rm -f .llsc.out; exit $$rc

jit-speed: lunaria test/libjitspeed.so
	@LD_LIBRARY_PATH="$(PWD):$(PWD)/runtime" ./lunaria test/libjitspeed.so 2>&1 \
	    | tee .jitspeed.out | grep -E 'jitspeed'; \
	grep -q 'RESULT PASS' .jitspeed.out; rc=$$?; rm -f .jitspeed.out; exit $$rc

# Guest-side dynamic-linker exercise: dlopen handles and their scopes, the
# per-thread dlerror, and what an unresolved symbol does.  Three fixtures out
# of one source: one that resolves, one with a strong undefined symbol (which
# must fail to load, as bionic's linker does) and one with a weak undefined
# symbol (which must load and read as NULL).  See test/dlopen_test.c.
test/libdlfixture.so: test/dlopen_fixture.c
	clang -target aarch64-linux-gnu -fPIC -shared -nostdlib -O1 -fuse-ld=lld \
	    -Wl,--unresolved-symbols=ignore-all -Wl,-soname,libdlfixture.so -Wl,-init,fixture_init -o $@ $<

test/libdlmissing.so: test/dlopen_fixture.c
	clang -target aarch64-linux-gnu -fPIC -shared -nostdlib -O1 -fuse-ld=lld \
	    -DREQUIRE_MISSING \
	    -Wl,--unresolved-symbols=ignore-all -Wl,-soname,libdlmissing.so -o $@ $<

test/libdlweak.so: test/dlopen_fixture.c
	clang -target aarch64-linux-gnu -fPIC -shared -nostdlib -O1 -fuse-ld=lld \
	    -DREQUIRE_WEAK \
	    -Wl,--unresolved-symbols=ignore-all -Wl,-soname,libdlweak.so -o $@ $<

test/libdltest.so: test/dlopen_test.c
	$(ABI64_CC) -std=c11 \
	    '-DDL_FIXTURE_DIR="$(PWD)/test"' \
	    -Wl,--unresolved-symbols=ignore-all -Wl,-soname,libdltest.so -o $@ $<

dl-test: lunaria test/dvm_test.dex test/libdltest.so test/libdlunrelated.so test/libdldependent.so test/libdlfixture.so test/libdlmissing.so \
         test/libdlweak.so
	@mkdir -p $(BUILD_DIR)/dltest-vm
	@cp test/dvm_test.dex $(BUILD_DIR)/dltest-vm/classes.dex
	@ANDROID_PACKAGE_CODE_PATH="$(BUILD_DIR)/dltest-vm" LD_LIBRARY_PATH="$(PWD):$(PWD)/runtime" ./lunaria test/libdltest.so 2>&1 \
	    | tee .dltest.out | grep -E 'dltest|cannot locate'; \
	grep -q 'RESULT PASS' .dltest.out; rc=$$?; rm -f .dltest.out; exit $$rc

# Guest-side JNI calling-convention exercise.  The dex declares `native`
# methods taking jlong / jfloat / jdouble — and more of them than either ABI
# has argument registers for — and the guest .so checks what actually arrived
# and what came back.  Built for both ABIs on purpose: armeabi-v7a passes
# floating point in even-aligned core register pairs (softfp), arm64-v8a in a
# separate v-register sequence, so one build proves nothing about the other.
test/abi_test_values.h test/abi_pkg/classes.dex: test/make_abi_dex.py test/make_dex.py
	python3 test/make_abi_dex.py test/abi_pkg/classes.dex test/abi_test_values.h

$(BUILD_DIR)/dvm_tls_exit_pkg/classes.dex: test/make_dvm_tls_exit_dex.py test/make_dex.py
	python3 test/make_dvm_tls_exit_dex.py $@

$(eval $(call GUEST_ABI_TEST,dvm_tls_exit,test/dvm_tls_exit.c,$(ABI32_CC)))
$(BUILD_DIR)/dvm_signal_wait_pkg/classes.dex: test/make_dvm_tls_exit_dex.py test/make_dex.py | $(BUILD_DIR)
	python3 test/make_dvm_tls_exit_dex.py $@ 7

.PHONY: dvm-signal-wait-test
dvm-signal-wait-test: lunaria $(BUILD_DIR)/dvm_signal_wait_pkg/classes.dex $(BUILD_DIR)/dvm_signal_wait64.so
	@ANDROID_PACKAGE_CODE_PATH=$(BUILD_DIR)/dvm_signal_wait_pkg LUNARIA_AUDIO=0 ./lunaria $(BUILD_DIR)/dvm_signal_wait64.so > $(BUILD_DIR)/dvm_signal_wait64.so.log 2>&1 || true
	@grep 'dvm-signal-wait' $(BUILD_DIR)/dvm_signal_wait64.so.log
	@grep -q 'RESULT PASS' $(BUILD_DIR)/dvm_signal_wait64.so.log

$(BUILD_DIR)/dvm_signal_wait64.so: test/dvm_signal_wait.c | $(BUILD_DIR)
	$(ABI64_CC) -o $@ $<

$(BUILD_DIR)/dvm_stop_world_pkg/classes.dex: test/make_dvm_tls_exit_dex.py test/make_dex.py | $(BUILD_DIR)
	python3 test/make_dvm_tls_exit_dex.py $@ 1

# Boehm's stop-the-world between a Java thread inside a native method and pthreads.
.PHONY: dvm-stop-world-test
dvm-stop-world-test: lunaria $(BUILD_DIR)/dvm_stop_world_pkg/classes.dex $(BUILD_DIR)/dvm_stop_world64.so
	@ANDROID_PACKAGE_CODE_PATH=$(BUILD_DIR)/dvm_stop_world_pkg LUNARIA_AUDIO=0 timeout 120s ./lunaria $(BUILD_DIR)/dvm_stop_world64.so > $(BUILD_DIR)/dvm_stop_world64.so.log 2>&1 || true
	@grep 'dvm-stop-world' $(BUILD_DIR)/dvm_stop_world64.so.log
	@grep -q 'RESULT PASS' $(BUILD_DIR)/dvm_stop_world64.so.log

$(BUILD_DIR)/dvm_stop_world64.so: test/dvm_stop_world.c | $(BUILD_DIR)
	$(ABI64_CC) -o $@ $<

$(BUILD_DIR)/dvm_llsc_pool_pkg/classes.dex: test/make_dvm_tls_exit_dex.py test/make_dex.py | $(BUILD_DIR)
	python3 test/make_dvm_tls_exit_dex.py $@ 8 --concurrent

# LL/SC from Java threads re-entering native code: callback JITs and monitor ids.
.PHONY: dvm-llsc-pool-test
dvm-llsc-pool-test: lunaria $(BUILD_DIR)/dvm_llsc_pool_pkg/classes.dex $(BUILD_DIR)/dvm_llsc_pool64.so
	@ANDROID_PACKAGE_CODE_PATH=$(BUILD_DIR)/dvm_llsc_pool_pkg LUNARIA_AUDIO=0 timeout 180s ./lunaria $(BUILD_DIR)/dvm_llsc_pool64.so > $(BUILD_DIR)/dvm_llsc_pool64.so.log 2>&1 || true
	@grep 'dvm-llsc-pool' $(BUILD_DIR)/dvm_llsc_pool64.so.log
	@grep -q 'RESULT PASS' $(BUILD_DIR)/dvm_llsc_pool64.so.log

$(BUILD_DIR)/dvm_llsc_pool64.so: test/dvm_llsc_pool.c | $(BUILD_DIR)
	$(ABI64_CC) -o $@ $<

.PHONY: dvm-tls-exit-test
$(BUILD_DIR)/dvm_tid_exhaustion_pkg/classes.dex: test/make_dvm_tls_exit_dex.py test/make_dex.py
	python3 test/make_dvm_tls_exit_dex.py $@ --tid-exhaustion
$(eval $(call GUEST_ABI_TEST,dvm_tid_exhaustion,test/dvm_tls_exit.c,$(ABI32_CC),-DTID_EXHAUSTION))

.PHONY: dvm-tid-exhaustion-test
dvm-tid-exhaustion-test: lunaria $(BUILD_DIR)/dvm_tid_exhaustion_pkg/classes.dex $(BUILD_DIR)/dvm_tid_exhaustion32.so $(BUILD_DIR)/dvm_tid_exhaustion64.so
	@for abi in 32 64; do \
	  ANDROID_PACKAGE_CODE_PATH=$(BUILD_DIR)/dvm_tid_exhaustion_pkg LUNARIA_AUDIO=0 timeout 90s ./lunaria $(BUILD_DIR)/dvm_tid_exhaustion$$abi.so > $(BUILD_DIR)/dvm_tid_exhaustion$$abi.log 2>&1; \
	  grep 'dvm-tid-exhaustion' $(BUILD_DIR)/dvm_tid_exhaustion$$abi.log; \
	  grep -q 'RESULT PASS' $(BUILD_DIR)/dvm_tid_exhaustion$$abi.log || exit 1; \
	done
$(eval $(call GUEST_ABI_TEST,tls_key,test/tls_key_test.c,$(ABI32_CC)))

$(eval $(call GUEST_ABI_TEST,gl_draw_path,test/gl_draw_path_test.c,$(ABI32_CC)))

# Many small draws with their state changes and uploads: what they draw, and ns per
# draw.  The second run is the general path, for comparison.
.PHONY: gl-draw-path-test
gl-draw-path-test: lunaria $(BUILD_DIR)/gl_draw_path32.so $(BUILD_DIR)/gl_draw_path64.so
	@set -e; for fast in 1 0; do echo "LUNARIA_GL_FAST=$$fast"; \
	    LUNARIA_GL_FAST=$$fast python3 test/run_guest_results.py $(BUILD_DIR)/gl_draw_path32.so $(BUILD_DIR)/gl_draw_path64.so; \
	    grep -h "ns/draw" $(BUILD_DIR)/gl_draw_path32.out $(BUILD_DIR)/gl_draw_path64.out; \
	done

$(eval $(call GUEST_ABI_TEST,svc_cost,test/svc_cost_test.c,$(ABI32_CC)))

# Prints ns per libc call and per plain loop iteration: the cost of leaving the JIT.
.PHONY: svc-cost-test
svc-cost-test: lunaria $(BUILD_DIR)/svc_cost32.so $(BUILD_DIR)/svc_cost64.so
	@python3 test/run_guest_results.py $(BUILD_DIR)/svc_cost32.so $(BUILD_DIR)/svc_cost64.so; \
	grep -h "ns/call" $(BUILD_DIR)/svc_cost32.out $(BUILD_DIR)/svc_cost64.out
$(eval $(call GUEST_ABI_TEST,pselect,test/pselect_test.c,$(ABI32_CC)))

.PHONY: pselect-test
pselect-test: lunaria $(BUILD_DIR)/pselect32.so $(BUILD_DIR)/pselect64.so
	@python3 test/run_guest_results.py $(BUILD_DIR)/pselect32.so $(BUILD_DIR)/pselect64.so
$(eval $(call GUEST_ABI_TEST,raw_errno,test/raw_errno_test.c,$(ABI32_CC)))

.PHONY: raw-errno-test
raw-errno-test: lunaria $(BUILD_DIR)/raw_errno32.so $(BUILD_DIR)/raw_errno64.so
	@python3 test/run_guest_results.py $(BUILD_DIR)/raw_errno32.so $(BUILD_DIR)/raw_errno64.so
$(eval $(call GUEST_ABI_TEST,jump_table,test/jump_table_test.c,$(ABI32_CC),-O2))

$(BUILD_DIR)/jump_table32t.so: test/jump_table_test.c | $(BUILD_DIR)
	clang -target armv7a-linux-gnueabi -mthumb -mfloat-abi=softfp -mfpu=vfpv3 $(ABI_TEST_CFLAGS) -O2 -o $@ $<

.PHONY: jump-table-test
jump-table-test: lunaria $(BUILD_DIR)/jump_table32.so $(BUILD_DIR)/jump_table32t.so $(BUILD_DIR)/jump_table64.so
	@python3 test/run_guest_results.py $(BUILD_DIR)/jump_table32.so $(BUILD_DIR)/jump_table32t.so $(BUILD_DIR)/jump_table64.so
.PHONY: tls-key-test
tls-key-test: lunaria $(BUILD_DIR)/tls_key32.so $(BUILD_DIR)/tls_key64.so
	@for so in $(BUILD_DIR)/tls_key32.so $(BUILD_DIR)/tls_key64.so; do \
	    for engines in 1 4; do \
	        timeout -k 2s 30s env LUNARIA_A64_ENGINES=$$engines ./lunaria "$$so" > "$$so.log" 2>&1; \
	        grep 'tlskey' "$$so.log"; \
	        grep -q 'RESULT PASS' "$$so.log" || exit 1; \
	    done; \
	done

dvm-tls-exit-test: lunaria $(BUILD_DIR)/dvm_tls_exit_pkg/classes.dex $(BUILD_DIR)/dvm_tls_exit32.so $(BUILD_DIR)/dvm_tls_exit64.so
	@for so in $(BUILD_DIR)/dvm_tls_exit32.so $(BUILD_DIR)/dvm_tls_exit64.so; do \
	    ANDROID_PACKAGE_CODE_PATH=$(BUILD_DIR)/dvm_tls_exit_pkg LUNARIA_AUDIO=0 ./lunaria "$$so" > "$$so.log" 2>&1 || true; \
	    grep 'dvm-tls-exit' "$$so.log"; \
	    grep -q 'RESULT PASS' "$$so.log" || exit 1; \
	done

$(BUILD_DIR)/library_reuse32.so: test/library_reuse_test.c | $(BUILD_DIR)
	$(ABI32_CC) '-DREUSE_LIBRARY_PATH="$(abspath $@)"' -o $@ $<
$(BUILD_DIR)/library_reuse64.so: test/library_reuse_test.c | $(BUILD_DIR)
	$(ABI64_CC) '-DREUSE_LIBRARY_PATH="$(abspath $@)"' -o $@ $<
.PHONY: library-reuse-test
library-reuse-test: lunaria $(BUILD_DIR)/library_reuse32.so $(BUILD_DIR)/library_reuse64.so
	@for abi in 32 64; do \
	    env -u LUNARIA_REUSE_INITIALIZED -u LUNARIA_REUSE_FAILED LUNARIA_PBUFFER=1 \
	        ./lunaria $(BUILD_DIR)/library_reuse$$abi.so > $(BUILD_DIR)/library-reuse$$abi.log 2>&1; \
	    grep libreuse $(BUILD_DIR)/library-reuse$$abi.log; \
	    ! grep -q 'FAIL' $(BUILD_DIR)/library-reuse$$abi.log || exit 1; \
	    grep -q 'RESULT PASS' $(BUILD_DIR)/library-reuse$$abi.log || exit 1; \
	done

$(eval $(call GUEST_ABI_TEST,fortify_strncat,test/fortify_strncat_test.c,$(ABI32_CC)))
$(eval $(call GUEST_ABI_TEST,fortify_strncat_overflow,test/fortify_strncat_test.c,$(ABI32_CC),-DTEST_OVERFLOW))
.PHONY: fortify-strncat-test
fortify-strncat-test: lunaria $(BUILD_DIR)/fortify_strncat32.so $(BUILD_DIR)/fortify_strncat64.so $(BUILD_DIR)/fortify_strncat_overflow32.so $(BUILD_DIR)/fortify_strncat_overflow64.so
	@for abi in 32 64; do \
	    LUNARIA_PBUFFER=1 ./lunaria $(BUILD_DIR)/fortify_strncat$$abi.so > $(BUILD_DIR)/fortify-strncat$$abi.log 2>&1; \
	    grep fortifycat $(BUILD_DIR)/fortify-strncat$$abi.log; \
	    grep -q 'RESULT PASS' $(BUILD_DIR)/fortify-strncat$$abi.log || exit 1; \
	    ! grep -q 'FAIL\|prevented' $(BUILD_DIR)/fortify-strncat$$abi.log || exit 1; \
	done
	@for abi in 32 64; do \
	    LUNARIA_PBUFFER=1 ./lunaria $(BUILD_DIR)/fortify_strncat_overflow$$abi.so > $(BUILD_DIR)/fortify-strncat-overflow$$abi.log 2>&1; \
	    grep FORTIFY $(BUILD_DIR)/fortify-strncat-overflow$$abi.log; \
	    grep -q 'FORTIFY.*strncat: prevented' $(BUILD_DIR)/fortify-strncat-overflow$$abi.log || exit 1; \
	    ! grep -q 'FAIL: overflow returned' $(BUILD_DIR)/fortify-strncat-overflow$$abi.log || exit 1; \
	done

$(BUILD_DIR)/image_string32.so: test/image_string_boundary.c | $(BUILD_DIR)
	$(ABI32_CC) -Wl,--section-start=.rodata=0x05000000 -o $@ $<
$(BUILD_DIR)/image_string64.so: test/image_string_boundary.c | $(BUILD_DIR)
	$(ABI64_CC) -Wl,--section-start=.rodata=0x05000000 -o $@ $<
.PHONY: image-string-test
image-string-test: lunaria $(BUILD_DIR)/image_string32.so $(BUILD_DIR)/image_string64.so
	@for abi in 32 64; do \
	    LUNARIA_PBUFFER=1 ./lunaria $(BUILD_DIR)/image_string$$abi.so > $(BUILD_DIR)/image-string$$abi.log 2>&1; \
	    grep image-string $(BUILD_DIR)/image-string$$abi.log; \
	    grep -q 'RESULT PASS' $(BUILD_DIR)/image-string$$abi.log || exit 1; \
	done

test/libabitest64.so: test/abi_test.c test/abi_test_values.h
	$(ABI64_CC) \
	    -Wl,-soname,libabitest64.so -o $@ $<

test/libabitest32.so: test/abi_test.c test/abi_test_values.h
	clang -target armv7a-linux-gnueabi -mfloat-abi=softfp -mfpu=vfpv3 \
	    $(ABI_TEST_CFLAGS) -Wl,-soname,libabitest32.so -o $@ $<

$(eval $(call GUEST_ABI_TEST,guest_string_boundary,test/guest_string_boundary.c,$(ABI32_CC)))
.PHONY: guest-string-test
guest-string-test: lunaria $(BUILD_DIR)/guest_string_boundary32.so $(BUILD_DIR)/guest_string_boundary64.so
	@for so in $(BUILD_DIR)/guest_string_boundary32.so $(BUILD_DIR)/guest_string_boundary64.so; do \
	    LUNARIA_AUDIO=0 ./lunaria "$$so" > "$$so.log" 2>&1 || true; \
	    grep 'string-boundary' "$$so.log"; \
	    grep -q 'RESULT PASS' "$$so.log" || exit 1; \
	done

$(eval $(call GUEST_ABI_TEST,guest_signal_suspend,test/guest_signal_suspend.c,$(ABI32_CC)))
$(eval $(call GUEST_ABI_TEST,raw_signal_action,test/raw_signal_action.c,$(ABI32_CC),-std=c11))
$(eval $(call GUEST_ABI_TEST,raw_memory_advice,test/raw_memory_advice.c,$(ABI32_CC),-std=c11))
$(eval $(call GUEST_ABI_TEST,mkdirat,test/mkdirat_test.c,$(ABI32_CC),-std=c11))
$(eval $(call GUEST_ABI_TEST,libc_extra,test/libc_extra_test.c,$(ABI32_CC),-std=c11 -DLUNARIA_TEST_ARTBASE_PATH='"$(abspath $(SYSLIB_DIR))/libartbase.so"'))
$(eval $(call GUEST_ABI_TEST,alooper_callback,test/alooper_callback_test.c,$(ABI32_CC),-std=c11))
.PHONY: alooper-callback-test
alooper-callback-test: lunaria $(BUILD_DIR)/alooper_callback32.so $(BUILD_DIR)/alooper_callback64.so
	@python3 test/run_guest_results.py $(BUILD_DIR)/alooper_callback32.so $(BUILD_DIR)/alooper_callback64.so

.PHONY: libc-extra-test
libc-extra-test: lunaria artlib $(BUILD_DIR)/libc_extra32.so $(BUILD_DIR)/libc_extra64.so
	@python3 test/run_guest_results.py $(BUILD_DIR)/libc_extra32.so $(BUILD_DIR)/libc_extra64.so
.PHONY: mkdirat-test
mkdirat-test: lunaria $(BUILD_DIR)/mkdirat32.so $(BUILD_DIR)/mkdirat64.so
	@mkdirat_root=$$(mktemp -d "$(BUILD_DIR)/mkdirat-test.XXXXXX") || exit 1; \
	    mkdir "$$mkdirat_root/files"; \
	    ANDROID_FILES_DIR="$$mkdirat_root/files" ANDROID_PACKAGE_NAME=test.mkdirat python3 test/run_guest_results.py $(BUILD_DIR)/mkdirat32.so $(BUILD_DIR)/mkdirat64.so; \
	    result=$$?; rm -rf "$$mkdirat_root"; exit $$result

$(eval $(call GUEST_ABI_TEST,raw_process_identity,test/raw_process_identity.c,$(ABI32_CC),-std=c11))
.PHONY: raw-identity-test
raw-identity-test: lunaria $(BUILD_DIR)/jni-array-owner/code/classes.dex $(BUILD_DIR)/raw_process_identity32.so $(BUILD_DIR)/raw_process_identity64.so
	@ANDROID_PACKAGE_CODE_PATH="$(BUILD_DIR)/jni-array-owner/code" python3 test/run_guest_results.py $(BUILD_DIR)/raw_process_identity32.so $(BUILD_DIR)/raw_process_identity64.so

.PHONY: raw-memory-test
raw-memory-test: lunaria $(BUILD_DIR)/raw_memory_advice32.so $(BUILD_DIR)/raw_memory_advice64.so
	@python3 test/run_guest_results.py $(BUILD_DIR)/raw_memory_advice32.so $(BUILD_DIR)/raw_memory_advice64.so

.PHONY: raw-signal-test
raw-signal-test: lunaria $(BUILD_DIR)/raw_signal_action32.so $(BUILD_DIR)/raw_signal_action64.so
	@python3 test/run_guest_results.py $(BUILD_DIR)/raw_signal_action32.so $(BUILD_DIR)/raw_signal_action64.so

$(eval $(call GUEST_ABI_TEST,jni_rsa_spec,test/jni_rsa_public_key_test.c,$(ABI32_CC),-std=c11))
.PHONY: jni-rsa-spec-test
jni-rsa-spec-test: lunaria $(BUILD_DIR)/jni-array-owner/code/classes.dex $(BUILD_DIR)/jni_rsa_spec32.so $(BUILD_DIR)/jni_rsa_spec64.so
	@ANDROID_PACKAGE_CODE_PATH="$(BUILD_DIR)/jni-array-owner/code" python3 test/run_guest_results.py $(BUILD_DIR)/jni_rsa_spec32.so $(BUILD_DIR)/jni_rsa_spec64.so

.PHONY: guest-signal-test
$(eval $(call GUEST_ABI_TEST,mutex_wake,test/mutex_wake_progress.c,$(ABI32_HFBARE_CC),-fno-builtin))
.PHONY: mutex-wake-test
mutex-wake-test: lunaria $(BUILD_DIR)/mutex_wake32.so $(BUILD_DIR)/mutex_wake64.so
	@for so in $(BUILD_DIR)/mutex_wake32.so $(BUILD_DIR)/mutex_wake64.so; do \
	    timeout 30s env LUNARIA_A64_ENGINES=1 LUNARIA_AUDIO=0 ./lunaria "$$so" > "$$so.log" 2>&1; \
	    grep 'mutex-wake.*RESULT' "$$so.log"; \
	    grep -q 'RESULT PASS' "$$so.log" || exit 1; \
	done

guest-signal-test: lunaria $(BUILD_DIR)/guest_signal_suspend32.so $(BUILD_DIR)/guest_signal_suspend64.so
	@for so in $(BUILD_DIR)/guest_signal_suspend32.so $(BUILD_DIR)/guest_signal_suspend64.so; do \
	    LUNARIA_AUDIO=0 ./lunaria "$$so" > "$$so.log" 2>&1 || true; \
	    grep 'signal-suspend' "$$so.log"; \
	    grep -q 'RESULT PASS' "$$so.log" || exit 1; \
	done

test/libschedtest64.so: test/sched_test.c
	$(ABI64_CC) \
	    -Wl,-soname,libschedtest64.so -o $@ $<

test/libgiltest.so: test/gil_test.c
	$(ABI64_CC) -std=c11 \
	    -Wl,-soname,libgiltest.so -o $@ $<

test/liblocktest.so: test/lock_test.c
	$(ABI64_CC) -std=c11 \
	    -Wl,-soname,liblocktest.so -o $@ $<

test/libjnicollections.so: test/jni_collections_test.c
	$(ABI64_CC) -std=c11 \
	    -Wl,-soname,libjnicollections.so -o $@ $<

test/libmprotectsyscall.so: test/mprotect_syscall_test.c
	$(ABI64_CC) -std=c11 \
	    -Wl,-soname,libmprotectsyscall.so -o $@ $<

.PHONY: mprotect-syscall-test
mprotect-syscall-test: lunaria test/libmprotectsyscall.so
	@timeout -k 2s 15s env LD_LIBRARY_PATH="$(CURDIR):$(CURDIR)/runtime" \
	    ./lunaria test/libmprotectsyscall.so > .mprotectsyscall.out 2>&1; \
	    grep 'mprotectsyscall.*RESULT' .mprotectsyscall.out; \
	    grep -q 'RESULT PASS' .mprotectsyscall.out && ! grep -q 'RESULT FAIL' .mprotectsyscall.out

test/libjnicontextpath.so: test/jni_context_path_test.c
	$(ABI64_CC) -std=c11 \
	    -Wl,-soname,libjnicontextpath.so -o $@ $<

test/libjnicontextpath-arm32.so: test/jni_context_path_test.c
	$(ABI32_HFBARE_CC) -std=c11 \
	    -Wl,-soname,libjnicontextpath-arm32.so -o $@ $<

test/libpackagepath64.so: test/package_data_path_test.c
	$(ABI64_CC) -std=c11 -o $@ $<
test/libpackagepath32.so: test/package_data_path_test.c
	$(ABI32_HFBARE_CC) -std=c11 -o $@ $<

.PHONY: package-data-path-test
package-data-path-test: lunaria test/libpackagepath64.so test/libpackagepath32.so
	@mkdir -p "$(BUILD_DIR)/package-data/app/files" "$(BUILD_DIR)/package-data/root"
	@printf 'private' > "$(BUILD_DIR)/package-data/app/files/marker"
	@env ANDROID_PACKAGE_NAME=test.paths \
	    ANDROID_FILES_DIR="$(abspath $(BUILD_DIR))/package-data/app/files" \
	    LUNARIA_GUEST_ROOT="$(abspath $(BUILD_DIR))/package-data/root" \
	    python3 test/run_guest_results.py test/libpackagepath64.so test/libpackagepath32.so

$(eval $(call GUEST_ABI_TEST,jni_orientation,test/jni_orientation_test.c,$(ABI32_CC),-std=c11))
.PHONY: jni-orientation-test
jni-orientation-test: lunaria $(BUILD_DIR)/jni_orientation32.so $(BUILD_DIR)/jni_orientation64.so test/dvm_test.dex
	@mkdir -p $(BUILD_DIR)/jni-orientation
	@cp test/dvm_test.dex $(BUILD_DIR)/jni-orientation/classes.dex
	@ANDROID_PACKAGE_CODE_PATH="$(BUILD_DIR)/jni-orientation" ANDROID_LAUNCH_ACTIVITY=android.app.Activity ANDROID_SCREEN_ORIENTATION=1 python3 test/run_guest_results.py $(BUILD_DIR)/jni_orientation32.so $(BUILD_DIR)/jni_orientation64.so

.PHONY: jni-context-path-test
jni-context-path-test: lunaria test/libjnicontextpath.so test/libjnicontextpath-arm32.so test/dvm_test.dex
	@mkdir -p $(BUILD_DIR)/jni-context-path
	@cp test/dvm_test.dex $(BUILD_DIR)/jni-context-path/classes.dex
	@rc=0; for abi in arm64 arm32; do \
	    lib=test/libjnicontextpath.so; test "$$abi" != arm32 || lib=test/libjnicontextpath-arm32.so; \
	    timeout -k 2s 20s env ANDROID_PACKAGE_CODE_PATH="$(BUILD_DIR)/jni-context-path" \
	        ANDROID_PACKAGE_NAME=test.contextpath \
	        LD_LIBRARY_PATH="$(CURDIR):$(CURDIR)/runtime" \
	        ./lunaria $$lib > .jnicontextpath-$$abi.out 2>&1; \
	    grep 'contextpath.*RESULT' .jnicontextpath-$$abi.out; \
	    grep -q 'RESULT PASS' .jnicontextpath-$$abi.out && ! grep -q 'RESULT FAIL' .jnicontextpath-$$abi.out || rc=1; \
	done; exit $$rc

$(eval $(call GUEST_ABI_TEST,jniweak,test/jni_weak_test.c,$(ABI32_CC),-std=c11))

.PHONY: jni-weak-test

$(eval $(call GUEST_ABI_TEST,guest-namespace,test/guest_namespace_test.c,$(ABI32_CC),-std=c11))

.PHONY: guest-namespace-test
guest-namespace-test: lunaria $(BUILD_DIR)/guest-namespace64.so $(BUILD_DIR)/guest-namespace32.so test/dvm_test.dex
	@mkdir -p $(BUILD_DIR)/guest-namespace-pkg
	@cp test/dvm_test.dex $(BUILD_DIR)/guest-namespace-pkg/classes.dex
	@ANDROID_PACKAGE_CODE_PATH="$(abspath $(BUILD_DIR))/guest-namespace-pkg" \
	    python3 test/run_guest_results.py $(BUILD_DIR)/guest-namespace64.so $(BUILD_DIR)/guest-namespace32.so

$(eval $(call GUEST_ABI_TEST,cpu-topology,test/cpu_topology_test.c,$(ABI32_CC),-std=c11))

.PHONY: cpu-topology-test
cpu-topology-test: lunaria $(BUILD_DIR)/cpu-topology64.so $(BUILD_DIR)/cpu-topology32.so test/dvm_test.dex
	@mkdir -p $(BUILD_DIR)/cpu-topology-pkg
	@cp test/dvm_test.dex $(BUILD_DIR)/cpu-topology-pkg/classes.dex
	@rc=0; for count in default 1 4 8 16 32 0 33 -1 invalid; do \
	    output="$(BUILD_DIR)/cpu-topology-$$count.log"; \
	    configured=$$count; test "$$count" != default || configured=; \
	    env LUNARIA_DEVICE=pixel6 LUNARIA_CPU_COUNT="$$configured" \
	        ANDROID_PACKAGE_CODE_PATH="$(abspath $(BUILD_DIR))/cpu-topology-pkg" \
	        python3 test/run_guest_results.py $(BUILD_DIR)/cpu-topology64.so $(BUILD_DIR)/cpu-topology32.so > "$$output" 2>&1 || rc=1; \
	    cat "$$output"; \
	    case "$$count" in default|0|33|-1|invalid) expected=8;; *) expected=$$count;; esac; \
	    awk -v expected="$$expected" 'index($$0,"RESULT PASS: java="expected" cpus="expected" proc="expected" mask="){n++} END{exit n!=2}' "$$output" || rc=1; \
	done; exit $$rc
jni-weak-test: lunaria runtime/libjvm.so $(BUILD_DIR)/jniweak64.so $(BUILD_DIR)/jniweak32.so test/dvm_test.dex
	@mkdir -p $(BUILD_DIR)/jniweak-pkg
	@cp test/dvm_test.dex $(BUILD_DIR)/jniweak-pkg/classes.dex
	@ANDROID_PACKAGE_CODE_PATH="$(abspath $(BUILD_DIR))/jniweak-pkg" python3 test/run_guest_results.py $(BUILD_DIR)/jniweak64.so $(BUILD_DIR)/jniweak32.so

test/libjnistring.so: test/jni_string_test.c
	$(ABI64_CC) -std=c11 \
	    -Wl,-soname,libjnistring.so -o $@ $<

test/libjnistring-arm32.so: test/jni_string_test.c
	$(ABI32_HFBARE_CC) -std=c11 \
	    -Wl,-soname,libjnistring-arm32.so -o $@ $<

.PHONY: jni-string-test
jni-string-test: lunaria test/libjnistring.so test/libjnistring-arm32.so test/dvm_test.dex
	@mkdir -p $(BUILD_DIR)/jni-string
	@cp test/dvm_test.dex $(BUILD_DIR)/jni-string/classes.dex
	@rc=0; for abi in arm64 arm32; do \
	    lib=test/libjnistring.so; test "$$abi" != arm32 || lib=test/libjnistring-arm32.so; \
	    timeout -k 2s 30s env ANDROID_PACKAGE_CODE_PATH="$(BUILD_DIR)/jni-string" \
	        LD_LIBRARY_PATH="$(CURDIR):$(CURDIR)/runtime" \
	        ./lunaria $$lib > .jnistring-$$abi.out 2>&1; \
	    grep 'jnistring.*RESULT' .jnistring-$$abi.out; \
	    grep -q 'RESULT PASS' .jnistring-$$abi.out && ! grep -q 'RESULT FAIL' .jnistring-$$abi.out || rc=1; \
	done; exit $$rc

test/libjnisleep.so: test/jni_sleep_test.c
	$(ABI64_CC) -std=c11 \
	    -Wl,-soname,libjnisleep.so -o $@ $<

.PHONY: jni-sleep-test
jni-sleep-test: lunaria test/libjnisleep.so test/dvm_test.dex
	@mkdir -p $(BUILD_DIR)/jni-sleep
	@cp test/dvm_test.dex $(BUILD_DIR)/jni-sleep/classes.dex
	@timeout -k 2s 30s env \
	    ANDROID_PACKAGE_CODE_PATH="$(BUILD_DIR)/jni-sleep" \
	    LUNARIA_A64_SELF_SCHED=1 \
	    LD_LIBRARY_PATH="$(CURDIR):$(CURDIR)/runtime" \
	    ./lunaria test/libjnisleep.so > .jnisleep.out 2>&1; \
	grep 'jnisleep.*\(elapsed\|RESULT\)' .jnisleep.out; \
	grep -q 'RESULT PASS' .jnisleep.out && ! grep -q 'RESULT FAIL' .jnisleep.out

test/libjniprefs-write.so: test/jni_prefs_test.c
	$(ABI64_CC) -std=c11 -DPREFS_WRITE=1 \
	    -Wl,-soname,libjniprefs-write.so -o $@ $<

test/libjniprefs-read.so: test/jni_prefs_test.c
	$(ABI64_CC) -std=c11 -DPREFS_WRITE=0 \
	    -Wl,-soname,libjniprefs-read.so -o $@ $<

test/libjniprefs-failure.so: test/jni_prefs_test.c
	$(ABI64_CC) -std=c11 -DPREFS_WRITE=2 \
	    -Wl,-soname,libjniprefs-failure.so -o $@ $<

test/libjniprefs-exit.so: test/jni_prefs_test.c
	$(ABI64_CC) -std=c11 -DPREFS_WRITE=3 \
	    -Wl,-soname,libjniprefs-exit.so -o $@ $<

test/libjniprefs-java-exit.so: test/jni_prefs_test.c
	$(ABI64_CC) -std=c11 -DPREFS_WRITE=4 \
	    -Wl,-soname,libjniprefs-java-exit.so -o $@ $<

test/libjniprefs-java-halt.so: test/jni_prefs_test.c
	$(ABI64_CC) -std=c11 -DPREFS_WRITE=5 \
	    -Wl,-soname,libjniprefs-java-halt.so -o $@ $<

test/libjniprefs-dex-exit.so: test/jni_prefs_test.c
	$(ABI64_CC) -std=c11 -DPREFS_WRITE=6 \
	    -Wl,-soname,libjniprefs-dex-exit.so -o $@ $<

$(BUILD_DIR)/jni-prefs-exit/code/classes.dex: test/make_jni_prefs_dex.py test/make_dex.py
	python3 test/make_jni_prefs_dex.py $@ java-exit

test/libjniprefs-onload-exit64.so: test/jni_prefs_test.c
	$(ABI64_CC) -std=c11 -DPREFS_WRITE=7 -o $@ $<
test/libjniprefs-onload-halt64.so: test/jni_prefs_test.c
	$(ABI64_CC) -std=c11 -DPREFS_WRITE=8 -o $@ $<
test/libjniprefs-onload-exit32.so: test/jni_prefs_test.c
	clang -target armv7a-linux-androideabi -mfloat-abi=softfp $(ABI_TEST_CFLAGS) -std=c11 -DPREFS_WRITE=7 -o $@ $<
test/libjniprefs-onload-halt32.so: test/jni_prefs_test.c
	clang -target armv7a-linux-androideabi -mfloat-abi=softfp $(ABI_TEST_CFLAGS) -std=c11 -DPREFS_WRITE=8 -o $@ $<

.PHONY: java-onload-exit-test
java-onload-exit-test: lunaria test/libjniprefs-onload-exit64.so test/libjniprefs-onload-halt64.so test/libjniprefs-onload-exit32.so test/libjniprefs-onload-halt32.so $(BUILD_DIR)/jni-prefs/code/classes.dex
	@rc=0; for abi in 64 32; do for mode in exit halt; do \
	    expected=29; if [ "$$mode" = halt ]; then expected=31; fi; \
	    status=0; timeout -k 2s 15s env \
	        ANDROID_PACKAGE_CODE_PATH="$(BUILD_DIR)/jni-prefs/code" \
	        LD_LIBRARY_PATH="$(CURDIR):$(CURDIR)/runtime" \
	        ./lunaria test/libjniprefs-onload-$$mode$$abi.so > .jniprefs-onload-$$mode$$abi.out 2>&1 || status=$$?; \
	    if [ "$$status" != "$$expected" ] || grep -q 'FAIL:' .jniprefs-onload-$$mode$$abi.out; then \
	        printf 'FAIL: %s/%s returned %s, expected %s\n' "$$abi" "$$mode" "$$status" "$$expected"; rc=1; \
	    else printf '%s/%s status=%s PASS\n' "$$abi" "$$mode" "$$status"; fi; \
	done; done; exit $$rc

.PHONY: java-process-exit-test
java-process-exit-test: lunaria test/libjniprefs-java-exit.so test/libjniprefs-java-halt.so test/libjniprefs-dex-exit.so $(BUILD_DIR)/jni-prefs/code/classes.dex $(BUILD_DIR)/jni-prefs-exit/code/classes.dex
	@rc=0; for mode in java-exit java-halt dex-exit; do \
	    expected=13; code="$(BUILD_DIR)/jni-prefs/code"; \
	    if [ "$$mode" = java-halt ]; then expected=19; fi; \
	    if [ "$$mode" = dex-exit ]; then expected=23; code="$(BUILD_DIR)/jni-prefs-exit/code"; fi; \
	    status=0; timeout -k 2s 15s env \
	        ANDROID_PACKAGE_CODE_PATH="$$code" ANDROID_LAUNCH_ACTIVITY=test.PreferencesActivity \
	        LD_LIBRARY_PATH="$(CURDIR):$(CURDIR)/runtime" \
	        ./lunaria test/libjniprefs-$$mode.so > .jniprefs-$$mode.out 2>&1 || status=$$?; \
	    if [ "$$status" != "$$expected" ] || grep -q 'FAIL:' .jniprefs-$$mode.out; then \
	        printf 'FAIL: %s returned %s, expected %s\n' "$$mode" "$$status" "$$expected"; rc=1; \
	    else printf '%s status=%s PASS\n' "$$mode" "$$status"; fi; \
	done; exit $$rc

$(BUILD_DIR)/jni-prefs/code/classes.dex: test/make_jni_prefs_dex.py test/make_dex.py
	python3 test/make_jni_prefs_dex.py $@

.PHONY: jni-prefs-test
jni-prefs-test: lunaria test/libjniprefs-write.so test/libjniprefs-read.so test/libjniprefs-failure.so test/libjniprefs-exit.so $(BUILD_DIR)/jni-prefs/code/classes.dex
	@mkdir -p $(BUILD_DIR)/jni-prefs/code $(BUILD_DIR)/jni-prefs/store
	@rm -f $(BUILD_DIR)/jni-prefs/store/native-regression.xml
	@touch $(BUILD_DIR)/jni-prefs/blocked
	@rc=0; for phase in write read failure; do \
	    prefs_dir="$(BUILD_DIR)/jni-prefs/store"; \
	    if [ "$$phase" = failure ]; then prefs_dir="$(BUILD_DIR)/jni-prefs/blocked"; fi; \
	    timeout -k 2s 30s env \
	        ANDROID_PREFS_DIR="$$prefs_dir" \
	        ANDROID_PACKAGE_CODE_PATH="$(BUILD_DIR)/jni-prefs/code" \
	        ANDROID_LAUNCH_ACTIVITY="test.PreferencesActivity" \
	        LD_LIBRARY_PATH="$(CURDIR):$(CURDIR)/runtime" \
	        ./lunaria test/libjniprefs-$$phase.so > .jniprefs-$$phase.out 2>&1 || rc=1; \
	    grep 'jniprefs.*RESULT' .jniprefs-$$phase.out; \
	    grep -q 'RESULT PASS' .jniprefs-$$phase.out || rc=1; \
	done; \
	    status=0; timeout -k 2s 30s env \
	        ANDROID_PACKAGE_CODE_PATH="$(BUILD_DIR)/jni-prefs/code" \
	        ANDROID_LAUNCH_ACTIVITY="test.PreferencesActivity" \
	        LD_LIBRARY_PATH="$(CURDIR):$(CURDIR)/runtime" \
	        ./lunaria test/libjniprefs-exit.so > .jniprefs-exit.out 2>&1 || status=$$?; \
	    if [ "$$status" != 7 ]; then printf 'FAIL: guest exit returned %s, expected 7\n' "$$status"; rc=1; fi; \
	    grep 'jniprefs.*RESULT' .jniprefs-exit.out; \
	    if grep -q 'FAIL: guest exit returned' .jniprefs-exit.out; then rc=1; fi; \
	    exit $$rc

.PHONY: jni-collections-test
jni-collections-test: lunaria test/libjnicollections.so test/dvm_test.dex
	@mkdir -p $(BUILD_DIR)/jni-collections
	@cp test/dvm_test.dex $(BUILD_DIR)/jni-collections/classes.dex
	@timeout -k 2s 30s env \
	    ANDROID_PACKAGE_CODE_PATH="$(BUILD_DIR)/jni-collections" \
	    LD_LIBRARY_PATH="$(CURDIR):$(CURDIR)/runtime" \
	    ./lunaria test/libjnicollections.so > .jnicollections.out 2>&1; \
	grep 'jnicollections.*RESULT' .jnicollections.out; \
	grep -q 'RESULT PASS' .jnicollections.out && ! grep -q 'RESULT FAIL' .jnicollections.out

$(BUILD_DIR)/primarymutex/libmain.so: test/primary_mutex_test.c
	@mkdir -p $(BUILD_DIR)/primarymutex
	$(ABI64_CC) -std=c11 \
	    -Wl,-soname,libmain.so -o $@ $<

$(BUILD_DIR)/native-activity/classes.dex: test/make_native_activity_dex.py test/make_dex.py
	python3 test/make_native_activity_dex.py $@

primary-mutex-test: lunaria $(BUILD_DIR)/primarymutex/libmain.so $(BUILD_DIR)/native-activity/classes.dex
	@rc=0; for mode in 0 1; do \
	    timeout 20s env LUNARIA_A64_SELF_SCHED=$$mode \
	        LUNARIA_MAX_FRAMES=1 \
	        ANDROID_PACKAGE_CODE_PATH="$(BUILD_DIR)/native-activity" \
	        ANDROID_LAUNCH_ACTIVITY=test.NativeActivityFixture \
	        LD_LIBRARY_PATH="$(CURDIR):$(CURDIR)/runtime" \
	        ./lunaria $(BUILD_DIR)/primarymutex/libmain.so > .primarymutex.out 2>&1; \
	    grep 'primarymutex.*RESULT' .primarymutex.out; \
	    grep -q 'RESULT PASS' .primarymutex.out || rc=1; \
	    grep -q 'RESULT FAIL' .primarymutex.out && rc=1; \
	done; exit $$rc

test/libfutextest.so: test/futex_test.c
	$(ABI64_CC) -std=c11 \
	    -Wl,-soname,libfutextest.so -o $@ $<

test/libsleeptest.so: test/sleep_test.c
	$(ABI64_CC) -std=c11 \
	    -Wl,-soname,libsleeptest.so -o $@ $<

test/libguestmem.so: test/guestmem_test.c
	$(ABI64_CC) -std=c11 \
	    -Wl,-soname,libguestmem.so -o $@ $<

test/libguestmem-arm32.so: test/guestmem_test.c
	$(ABI32_HFBARE_CC) -std=c11 \
	    -Wl,-soname,libguestmem-arm32.so -o $@ $<

test/libmapstest.so: test/maps_test.c
	$(ABI64_CC) -std=c11 \
	    -Wl,-soname,libmapstest.so -o $@ $<

test/libmapstest-arm32.so: test/maps_test.c
	$(ABI32_HFBARE_CC) -std=c11 \
	    -Wl,-soname,libmapstest-arm32.so -o $@ $<

test/libmmaptest.so: test/mmap_test.c
	$(ABI64_CC) -std=c11 \
	    -Wl,-soname,libmmaptest.so -o $@ $<

test/libheaptest.so: test/heap_test.c
	$(ABI64_CC) -std=c11 \
	    -Wl,-soname,libheaptest.so -o $@ $<

test/libheaptest-arm32.so: test/heap_test.c
	$(ABI32_HFBARE_CC) -std=c11 \
	    -Wl,-soname,libheaptest-arm32.so -o $@ $<

test/libicachesync.so: test/icache_sync_test.c
	$(ABI64_CC) -std=c11 \
	    -Wl,-soname,libicachesync.so -o $@ $<

test/libmutexstress.so: test/mutex_stress_test.c
	$(ABI64_CC) -std=c11 \
	    -Wl,-soname,libmutexstress.so -o $@ $<

test/libfdcallback.so: test/fd_callback_test.c
	$(ABI64_CC) -std=c11 \
	    -Wl,-soname,libfdcallback.so -o $@ $<

test/libthreadstart.so: test/thread_start_test.c
	$(ABI64_CC) -std=c11 \
	    -Wl,-soname,libthreadstart.so -o $@ $<

test/libatforktest.so: test/atfork_test.c
	$(ABI64_CC) -std=c11 \
	    -Wl,-soname,libatforktest.so -o $@ $<

$(BUILD_DIR)/fork-isolation64.so: test/guest_fork_isolation_test.c | $(BUILD_DIR)
	$(ABI64_ANDROID_CC) -std=c11 -o $@ $<

$(BUILD_DIR)/flock-wait64.so: test/guest_flock_wait_test.c | $(BUILD_DIR)
	$(ABI64_ANDROID_CC) -std=c11 -o $@ $<

# A blocking flock() waits as a guest thread; the holder keeps running.
.PHONY: flock-wait-test
flock-wait-test: lunaria $(BUILD_DIR)/flock-wait64.so
	@python3 test/run_guest_results.py $(BUILD_DIR)/flock-wait64.so

.PHONY: fork-isolation-test
fork-isolation-test: lunaria $(BUILD_DIR)/fork-isolation64.so
	@python3 test/run_guest_results.py $(BUILD_DIR)/fork-isolation64.so

atfork-test: lunaria test/libatforktest.so
	@timeout -k 2s 12s env LUNARIA_A64_ENGINES=4 \
	    LD_LIBRARY_PATH="$(PWD):$(PWD)/runtime" \
	    ./lunaria test/libatforktest.so > .atfork.out 2>&1; \
	grep 'atfork' .atfork.out; \
	grep -q 'parent .*RESULT PASS' .atfork.out && \
	grep -q 'child .*RESULT PASS' .atfork.out && ! grep -q 'RESULT FAIL' .atfork.out

# pthread_create must make the new thread runnable now, not at the next frame:
# a guest that starts a worker and times its answer (an anti-tamper module
# does exactly that) reads a late start as a failed check.
thread-start-test: lunaria test/libthreadstart.so
	@timeout -k 2s 30s env LUNARIA_A64_ENGINES=4 \
	    LD_LIBRARY_PATH="$(PWD):$(PWD)/runtime" \
	    ./lunaria test/libthreadstart.so > .threadstart.out 2>&1; \
	grep 'threadstart' .threadstart.out; \
	grep -q 'RESULT PASS' .threadstart.out && ! grep -q 'RESULT FAIL' .threadstart.out

# Contended locks, many threads.  sched-test covers one waiter and one holder;
# this covers the shape that actually stalls titles, and it runs at one engine
# and at four because the hand-off that goes missing is a concurrency bug.
# See test/mutex_stress_test.c for what each round proves.
# The guest allocator: alignment, no overlap, nothing written past a block,
# calloc zeroed, realloc preserving.  Cross Worlds dies with MallocBinned2's
# own canary check, which is the same failure one layer up, so this is the
# layer to be sure of first.  See test/heap_test.c for what each round proves.
# Every write the emulator performs into guest memory on the guest's behalf:
# does it stay inside the length it was given, and is the result right?  A
# host implementation that runs one byte past its destination corrupts the
# guest heap with nothing to attribute it to -- which is the shape of the
# MallocBinned2 canary failure Cross Worlds dies with.  See
# test/guestmem_test.c for the contract each case checks.
# "Does a wait let anyone else run?"  mutex-test covers hand-over; this covers
# the failure that actually stopped Cross Worlds -- a wait held the ARM
# execution lock, so the only thread that could end the wait could never be
# scheduled.  Every round is "A can only release this by running, B waits for
# it".  See test/lock_test.c.
# The DVM interpreter lock from the guest side: nearly every JNI entry point
# takes it, so it is a process-wide chokepoint for anything that talks to Java
# -- and it has been the visible cause of a stall (Cross Worlds' background
# download: "interpreter lock: held 30%, 7653.0 ms summed wait, worst single
# wait 570.9 ms" while the execution lock sat at 1%).  See test/gil_test.c.
gil-test: lunaria test/libgiltest.so
	@rc=0; for n in 1 4; do \
	    printf '=== %s engine(s)\n' "$$n"; \
	    timeout -k 2s 180s env LUNARIA_A64_ENGINES=$$n \
	        LD_LIBRARY_PATH="$(PWD):$(PWD)/runtime" \
	        ./lunaria test/libgiltest.so > .giltest.out 2>&1; \
	    grep -E 'giltest|\[gil\]' .giltest.out || \
	        printf 'no verdict: the guest never reached the report\n'; \
	    grep -q 'RESULT PASS' .giltest.out || rc=1; \
	    rm -f .giltest.out; \
	done; exit $$rc

lock-test: lunaria test/liblocktest.so
	@rc=0; for n in 1 4; do \
	    printf '=== %s engine(s)\n' "$$n"; \
	    timeout -k 2s 180s env LUNARIA_A64_ENGINES=$$n \
	        LD_LIBRARY_PATH="$(PWD):$(PWD)/runtime" \
	        ./lunaria test/liblocktest.so > .locktest.out 2>&1; \
	    grep 'locktest' .locktest.out || \
	        printf 'no verdict: the guest never reached the report\n'; \
	    grep -q 'RESULT PASS' .locktest.out || rc=1; \
	    rm -f .locktest.out; \
	done; exit $$rc

# futex(2) itself: bionic builds every mutex, condvar, join and semaphore on
# it, so a wrong answer here is a deadlock or a busy loop somewhere else.
futex-test: lunaria test/libfutextest.so
	@rc=0; for n in 1 4; do \
	    printf '=== %s engine(s)\n' "$$n"; \
	    timeout -k 2s 180s env LUNARIA_A64_ENGINES=$$n \
	        LD_LIBRARY_PATH="$(PWD):$(PWD)/runtime" \
	        ./lunaria test/libfutextest.so > .futextest.out 2>&1; \
	    grep 'futextest' .futextest.out || \
	        printf 'no verdict: the guest never reached the report\n'; \
	    grep -q 'RESULT PASS' .futextest.out || rc=1; \
	    rm -f .futextest.out; \
	done; exit $$rc

# Sleeping: the one wait whose right answer is known in advance.  Run with a
# short callback watchdog on purpose — round 5 sleeps for longer than it, and a
# watchdog meant for locks that can never be granted must not touch a sleep.
sleep-test: lunaria test/libsleeptest.so
	@rc=0; for n in 1 4; do \
	    printf '=== %s engine(s)\n' "$$n"; \
	    timeout -k 2s 120s env LUNARIA_A64_ENGINES=$$n LUNARIA_CB_SECONDS=2 \
	        LD_LIBRARY_PATH="$(PWD):$(PWD)/runtime" \
	        ./lunaria test/libsleeptest.so > .sleeptest.out 2>&1; \
	    grep -E 'sleeptest|cb64' .sleeptest.out || \
	        printf 'no verdict: the guest never reached the report\n'; \
	    grep -q 'RESULT PASS' .sleeptest.out || rc=1; \
	    rm -f .sleeptest.out; \
	done; exit $$rc

guestmem-test: lunaria test/libguestmem.so test/libguestmem-arm32.so
	@rc=0; for abi in arm64 arm32; do \
	    lib=test/libguestmem.so; test "$$abi" != arm32 || lib=test/libguestmem-arm32.so; \
	    timeout -k 2s 120s env LUNARIA_A64_ENGINES=4 \
	    LD_LIBRARY_PATH="$(PWD):$(PWD)/runtime" \
	    ./lunaria $$lib > .guestmem-$$abi.out 2>&1; \
	grep 'guestmem' .guestmem-$$abi.out || \
	    printf 'no verdict: the guest never reached the report\n'; \
	grep -q 'RESULT PASS' .guestmem-$$abi.out && ! grep -q 'RESULT FAIL' .guestmem-$$abi.out || rc=1; \
	done; exit $$rc

test/libprofilemaps64.so: test/profile_maps_test.c
	$(ABI64_CC) -std=c11 -o $@ $<

test/libprofilemaps32.so: test/profile_maps_test.c
	$(ABI32_HFBARE_CC) -std=c11 -o $@ $<

test/libframeworkbitmap64.so: test/jni_framework_bitmap_test.c
	$(ABI64_CC) -std=c11 -o $@ $<

test/libframeworkbitmap32.so: test/jni_framework_bitmap_test.c
	$(ABI32_HFBARE_CC) -std=c11 -o $@ $<

.PHONY: framework-bitmap-test
framework-bitmap-test: lunaria test/libframeworkbitmap64.so test/libframeworkbitmap32.so $(BUILD_DIR)/jni-array-owner/code/classes.dex
	@rc=0; for abi in 64 32; do \
	    output="$(BUILD_DIR)/framework-bitmap-$$abi.log"; \
	    timeout -k 2s 30s env ANDROID_PACKAGE_CODE_PATH="$(BUILD_DIR)/jni-array-owner/code" \
	        ./lunaria test/libframeworkbitmap$$abi.so > "$$output" 2>&1; \
	    grep 'frameworkbitmap.*RESULT' "$$output"; \
	    grep -q 'frameworkbitmap.*RESULT PASS' "$$output" || rc=1; \
	done; exit $$rc

.PHONY: profile-maps-test
profile-maps-test: lunaria test/libprofilemaps64.so test/libprofilemaps32.so
	@rc=0; for layout in data/test.maps profiles/test.maps/profile-2; do \
	    files="$(abspath $(BUILD_DIR))/profile-maps/$$layout/files"; mkdir -p "$$files"; \
	    for abi in 64 32; do \
	        cp test/libprofilemaps$$abi.so "$$files/opaque-module"; \
	        output="$(BUILD_DIR)/profile-maps-$$abi-$$(echo $$layout | tr / _).log"; \
	        timeout -k 2s 20s env ANDROID_PACKAGE_NAME=test.maps ANDROID_FILES_DIR="$$files" \
	            ./lunaria "$$files/opaque-module" > "$$output" 2>&1; \
	        grep 'profilemaps.*RESULT' "$$output"; \
	        grep -q 'profilemaps.*RESULT PASS' "$$output" || rc=1; \
	    done; \
	done; exit $$rc

maps-test: lunaria test/libmapstest.so test/libmapstest-arm32.so
	@rc=0; for abi in arm64 arm32; do \
	    lib=test/libmapstest.so; test "$$abi" != arm32 || lib=test/libmapstest-arm32.so; \
	    timeout -k 2s 120s env LD_LIBRARY_PATH="$(PWD):$(PWD)/runtime" \
	        ./lunaria $$lib > .mapstest-$$abi.out 2>&1; \
	    grep 'mapstest' .mapstest-$$abi.out || \
	        printf 'no verdict: the guest never reached the report\n'; \
	    grep -q 'RESULT PASS' .mapstest-$$abi.out && ! grep -q 'RESULT FAIL' .mapstest-$$abi.out || rc=1; \
	done; exit $$rc

test/libndkreader.so: test/ndk_image_reader_test.c
	$(ABI64_CC) -std=c11 -o $@ $<

test/libndkreader-arm32.so: test/ndk_image_reader_test.c
	$(ABI32_HFBARE_CC) -std=c11 -o $@ $<

.PHONY: ndk-image-reader-test
$(BUILD_DIR)/ndkreader-pkg/classes.dex: test/dvm_test.dex
	mkdir -p $(BUILD_DIR)/ndkreader-pkg
	cp $< $@

ndk-image-reader-test: lunaria test/libndkreader.so test/libndkreader-arm32.so $(BUILD_DIR)/ndkreader-pkg/classes.dex
	@rc=0; for abi in arm64 arm32; do \
	    lib=test/libndkreader.so; test "$$abi" != arm32 || lib=test/libndkreader-arm32.so; \
	    timeout -k 2s 120s env ANDROID_PACKAGE_CODE_PATH="$(BUILD_DIR)/ndkreader-pkg" \
	        LD_LIBRARY_PATH="$(PWD):$(PWD)/runtime" \
	        ./lunaria $$lib > $(BUILD_DIR)/ndkreader-$$abi.log 2>&1; \
	    grep 'ndkreader' $(BUILD_DIR)/ndkreader-$$abi.log; \
	    grep -q 'RESULT PASS' $(BUILD_DIR)/ndkreader-$$abi.log && \
	        ! grep -q 'RESULT FAIL' $(BUILD_DIR)/ndkreader-$$abi.log || rc=1; \
	done; exit $$rc

mmap-test: lunaria test/libmmaptest.so
	@rc=0; for n in 1 4; do \
	    printf '=== %s engine(s)\n' "$$n"; \
	    timeout -k 2s 120s env LUNARIA_A64_ENGINES=$$n \
	        LD_LIBRARY_PATH="$(PWD):$(PWD)/runtime" \
	        ./lunaria test/libmmaptest.so > .mmaptest.out 2>&1; \
	    grep 'mmaptest' .mmaptest.out || \
	        printf 'no verdict: the guest never reached the report\n'; \
	    grep -q 'RESULT PASS' .mmaptest.out || rc=1; \
	    ! grep -q 'RESULT FAIL' .mmaptest.out || rc=1; \
	    rm -f .mmaptest.out; \
	done; exit $$rc

heap-test: lunaria test/libheaptest.so
	@rc=0; for n in 1 4; do \
	    printf '=== %s engine(s)\n' "$$n"; \
	    timeout -k 2s 120s env LUNARIA_A64_ENGINES=$$n \
	        LD_LIBRARY_PATH="$(PWD):$(PWD)/runtime" \
	        ./lunaria test/libheaptest.so > .heaptest.out 2>&1; \
	    grep 'heaptest' .heaptest.out || \
	        printf 'no verdict: the guest never reached the report\n'; \
	    grep -q 'RESULT PASS' .heaptest.out || rc=1; \
	    rm -f .heaptest.out; \
	done; exit $$rc

$(BUILD_DIR)/heap-window32.so: test/heap_window_test.c | $(BUILD_DIR)
	$(ABI32_HFBARE_CC) -std=c11 -fno-builtin -o $@ $<
.PHONY: heap-window-test
heap-window-test: lunaria $(BUILD_DIR)/heap-window32.so
	@python3 test/run_guest_results.py $(BUILD_DIR)/heap-window32.so

.PHONY: heap-arm32-test
heap-arm32-test: lunaria test/libheaptest-arm32.so
	@timeout -k 2s 120s ./lunaria test/libheaptest-arm32.so > .heaptest-arm32.out 2>&1; \
	status=$$?; \
	grep 'heaptest' .heaptest-arm32.out; \
	test $$status -le 1 && grep -q 'RESULT PASS' .heaptest-arm32.out && \
	    ! grep -Eq 'RESULT FAIL|\[fatal\]|\[host-abort\]' .heaptest-arm32.out

# Pure C allocator core, also checked by sanitizers on hosts without an
# AArch64 linker (where the guest-facing heap-test cannot be built).
heap-core-test: | $(BUILD_DIR)
	$(CC) -std=c11 -O1 -g -fsanitize=address,undefined \
	    -fno-omit-frame-pointer test/heap_core_test.c -o $(BUILD_DIR)/heap_core_test
	$(BUILD_DIR)/heap_core_test

# A guest mprotect(PROT_EXEC) is an instruction-cache synchronization point.
# Run only with four engines: this specifically checks that an engine already
# inside Run() is halted before it can execute a translation another engine
# has invalidated.
icache-sync-test: lunaria test/libicachesync.so
	@timeout -k 2s 30s env LUNARIA_A64_ENGINES=4 \
	    LD_LIBRARY_PATH="$(PWD):$(PWD)/runtime" \
	    ./lunaria test/libicachesync.so > .icachesync.out 2>&1; \
	grep 'icachesync' .icachesync.out || \
	    printf 'no verdict: the guest never reached the report\n'; \
	rc=0; grep -q 'RESULT PASS' .icachesync.out || rc=1; \
	rm -f .icachesync.out; exit $$rc

$(BUILD_DIR)/cacheflush-range32.so: test/cacheflush_range_test.c | $(BUILD_DIR)
	$(ABI32_ARM_CC) -std=c11 $< -o $@
.PHONY: cacheflush-range-test
cacheflush-range-test: lunaria $(BUILD_DIR)/cacheflush-range32.so
	@python3 test/run_guest_results.py $(BUILD_DIR)/cacheflush-range32.so

mutex-test: lunaria test/libmutexstress.so
	@for n in 1 4; do \
	    env LUNARIA_A64_ENGINES=$$n \
	        LD_LIBRARY_PATH="$(PWD):$(PWD)/runtime" \
	        python3 test/run_guest_results.py test/libmutexstress.so || exit 1; \
	done

fd-callback-test: lunaria test/libfdcallback.so
	@timeout -k 2s 12s env LUNARIA_A64_ENGINES=1 \
	    LD_LIBRARY_PATH="$(PWD):$(PWD)/runtime" \
	    ./lunaria test/libfdcallback.so > .fdcallback.out 2>&1; \
	grep 'fdcallback' .fdcallback.out; \
	grep -q 'RESULT PASS' .fdcallback.out && ! grep -q 'RESULT FAIL' .fdcallback.out

# Scheduler hand-off: a thread parked on a mutex must be woken by the release,
# not by whether a scheduler pass happens to sample the lock while it is free.
# armeabi-v7a is not covered — see the comment in test/sched_test.c.
sched-test: lunaria test/libschedtest64.so
	@LD_LIBRARY_PATH="$(PWD):$(PWD)/runtime" ./lunaria test/libschedtest64.so 2>&1 \
	    | tee .schedtest.out | grep -E 'schedtest' || true; \
	rc=0; grep -q 'RESULT PASS' .schedtest.out || rc=1; \
	rm -f .schedtest.out; exit $$rc

# As with net-test, the loader exits non-zero because a bare .so has no game
# entry point; the verdict is the test's own RESULT line.
abi-test: lunaria test/libabitest64.so test/libabitest32.so test/abi_pkg/classes.dex
	@rc=0; for so in test/libabitest64.so test/libabitest32.so; do \
	    printf '=== %s\n' "$$so"; \
	    ANDROID_PACKAGE_CODE_PATH="$(PWD)/test/abi_pkg" \
	    LD_LIBRARY_PATH="$(PWD):$(PWD)/runtime" ./lunaria $$so 2>&1 \
	        | tee .abitest.out | grep -E 'abitest|^\[dvm\]' || true; \
	    grep -q 'RESULT PASS' .abitest.out || rc=1; \
	    grep -q 'VARARGS 11 22 33 44 55 66 ok 1122334455667788' .abitest.out \
	        || { printf 'FAIL: host mis-formatted the guest log line\n'; rc=1; }; \
	    rm -f .abitest.out; \
	done; exit $$rc

# Build dynarmic A32 JIT library (Release, A32 frontend only)
# Bundled externals are forced: the link line below uses externals/{fmt,mcl,zydis}
# archives, which CMake does not build when a system fmt/mcl/zydis is installed
# (e.g. libfmt-dev on Debian/Ubuntu).
DYNARMIC_DIR     = dynarmic
DYNARMIC_BUILD  ?= $(DYNARMIC_DIR)/build
DYNARMIC_LIB     = $(DYNARMIC_BUILD)/src/dynarmic/libdynarmic.a
DYNARMIC_FMT_LIB = $(DYNARMIC_BUILD)/externals/fmt/libfmt.a
DYNARMIC_MCL_LIB = $(DYNARMIC_BUILD)/externals/mcl/src/libmcl.a
DYNARMIC_ZYD_LIB = $(DYNARMIC_BUILD)/externals/zydis/libZydis.a
DYNARMIC_ZYC_LIB = $(DYNARMIC_BUILD)/externals/zydis/zycore/libZycore.a
# CMake owns the individual object graph, but make still has to know when to
# invoke CMake.  Depending only on an already-existing archive made edits to
# Dynarmic source silently leave Lunaria linked against yesterday's code.
# Keep generated build/ files out of this list; only inputs may trigger it.
# *.inc counts: dynarmic's memory emitters live in emit_x64_memory.cpp.inc, so
# leaving that extension out is exactly the silent staleness above.
DYNARMIC_SOURCES := $(shell find $(DYNARMIC_DIR)/src \
	$(DYNARMIC_DIR)/externals/mcl/include \
	$(DYNARMIC_DIR)/externals/mcl/src \
	-type f \( -name '*.c' -o -name '*.cpp' -o -name '*.h' -o -name '*.hpp' \
	            -o -name '*.inc' \) 2>/dev/null)

DYNARMIC_INCS = \
	-I$(DYNARMIC_DIR)/src \
	-I$(DYNARMIC_DIR)/externals/mcl/include \
	-I$(DYNARMIC_DIR)/externals/fmt/include \
	-I$(DYNARMIC_DIR)/externals/zydis/include \
	-I$(DYNARMIC_DIR)/externals/zydis/zycore/include \
	-I$(DYNARMIC_BUILD)/externals/zydis \
	-I$(DYNARMIC_BUILD)/externals/zydis/zycore

# The target architecture, as the compiler that builds the emulator sees it,
# so a cross compiler (CC=x86_64-linux-gnu-gcc on an arm64 machine) is judged
# by what it produces and not by the machine it runs on.
LUNA_TARGET_ARCH ?= $(firstword $(subst -, ,$(shell $(CC) -dumpmachine 2>/dev/null)))
ifneq (,$(filter arm64 aarch64,$(LUNA_TARGET_ARCH)))
DYNARMIC_X86 =
else
DYNARMIC_X86 = 1
endif

ifeq (,$(DYNARMIC_X86))
# Dynarmic's native arm64 backend emits A64 directly and does not build the
# x86-only Zydis disassembler archives.
DYNARMIC_LIBS = $(DYNARMIC_LIB) $(DYNARMIC_FMT_LIB) $(DYNARMIC_MCL_LIB)
else
DYNARMIC_LIBS = \
	$(DYNARMIC_LIB) $(DYNARMIC_FMT_LIB) $(DYNARMIC_MCL_LIB) \
	$(DYNARMIC_ZYD_LIB) $(DYNARMIC_ZYC_LIB)
endif

# dist-stage forces the outer Make build. Let CMake rebuild its own objects
# only when inputs changed or its cache belonged to a different checkout.
$(DYNARMIC_LIB): $(DYNARMIC_SOURCES) $(DYNARMIC_DIR)/CMakeLists.txt
	@set -e; \
	source=$$(cd "$(DYNARMIC_DIR)" && pwd -P); \
	cache="$(DYNARMIC_BUILD)/CMakeCache.txt"; \
	clean_first=; \
	if [ -f "$$cache" ]; then \
	    cached_source=$$(sed -n 's/^CMAKE_HOME_DIRECTORY:INTERNAL=//p' "$$cache"); \
	    if [ "$$cached_source" != "$$source" ]; then \
	        printf 'Dynarmic: resetting CMake cache from %s\n' "$$cached_source"; \
	        $(RM) -r "$$cache" "$(DYNARMIC_BUILD)/CMakeFiles"; \
	        clean_first=--clean-first; \
	    fi; \
	fi; \
	$(CMAKE) -Wno-dev -DCMAKE_WARN_DEPRECATED=OFF \
	    -B "$(DYNARMIC_BUILD)" -S "$$source" \
	    -DDYNARMIC_WARNINGS_AS_ERRORS=OFF \
	    -DDYNARMIC_TESTS=OFF \
	    -DCMAKE_BUILD_TYPE=Release \
	    -DCMAKE_INTERPROCEDURAL_OPTIMIZATION=$(DYNARMIC_IPO) \
	    -DDYNARMIC_USE_BUNDLED_EXTERNALS=ON \
	    $(DYNARMIC_CMAKE_FLAGS) \
	    -DDYNARMIC_FRONTENDS="A32;A64" \
	    -DCMAKE_POLICY_VERSION_MINIMUM=3.5; \
	MAKEFLAGS= MFLAGS= $(CMAKE) --build "$(DYNARMIC_BUILD)" $$clean_first -j$(DYNARMIC_JOBS)

# These archives are emitted by the same CMake build.  Listing the relation
# keeps a clean tree buildable: otherwise make sees them as prerequisites of
# lunaria but has no rule with which to create them.
$(DYNARMIC_FMT_LIB) $(DYNARMIC_MCL_LIB): $(DYNARMIC_LIB)
ifneq (,$(DYNARMIC_X86))
$(DYNARMIC_ZYD_LIB) $(DYNARMIC_ZYC_LIB): $(DYNARMIC_LIB)
endif

test/test_fp_muladd32: test/test_fp_muladd32.cpp $(DYNARMIC_LIB)
	$(CXX) -std=c++20 -O2 -g \
	    $(DYNARMIC_INCS) \
	    test/test_fp_muladd32.cpp \
	    $(DYNARMIC_LIB) $(DYNARMIC_MCL_LIB) $(DYNARMIC_FMT_LIB) \
	    -lpthread -o $@

fp-muladd32-test: test/test_fp_muladd32
	./test/test_fp_muladd32

$(BUILD_DIR)/test_precise_abort: test/precise_abort_test.cpp $(DYNARMIC_LIB) | $(BUILD_DIR)
	$(CXX) -std=c++20 -O2 -g $(DYNARMIC_INCS) $< \
	    $(DYNARMIC_LIBS) -lpthread -o $@
.PHONY: precise-abort-test
precise-abort-test: $(BUILD_DIR)/test_precise_abort
	$(BUILD_DIR)/test_precise_abort

$(BUILD_DIR)/test_bitfield: test/bitfield_test.cpp $(DYNARMIC_LIB) | $(BUILD_DIR)
	$(CXX) -std=c++20 -O2 -g $(DYNARMIC_INCS) $< \
	    $(DYNARMIC_LIBS) -lpthread -o $@
.PHONY: bitfield-test
bitfield-test: $(BUILD_DIR)/test_bitfield
	$(BUILD_DIR)/test_bitfield

$(BUILD_DIR)/test_trace_exit: test/trace_exit_test.cpp $(DYNARMIC_LIB) | $(BUILD_DIR)
	$(CXX) -std=c++20 -O2 -g $(DYNARMIC_INCS) $< \
	    $(DYNARMIC_LIBS) -lpthread -o $@
.PHONY: trace-exit-test
trace-exit-test: $(BUILD_DIR)/test_trace_exit
	$(BUILD_DIR)/test_trace_exit

$(BUILD_DIR)/test_fastmem_fold: test/fastmem_fold_test.cpp $(DYNARMIC_LIB) | $(BUILD_DIR)
	$(CXX) -std=c++20 -O2 -g $(DYNARMIC_INCS) $< \
	    $(DYNARMIC_LIBS) -lpthread -o $@
.PHONY: fastmem-fold-test
fastmem-fold-test: $(BUILD_DIR)/test_fastmem_fold
	$(BUILD_DIR)/test_fastmem_fold

$(BUILD_DIR)/test_fastmem_fault: test/fastmem_fault_test.cpp $(DYNARMIC_LIB) | $(BUILD_DIR)
	$(CXX) -std=c++20 -O2 -g $(DYNARMIC_INCS) $< \
	    $(DYNARMIC_LIBS) -lpthread -o $@
.PHONY: fastmem-fault-test
fastmem-fault-test: $(BUILD_DIR)/test_fastmem_fault
	$(BUILD_DIR)/test_fastmem_fault

$(BUILD_DIR)/ndk_media_format64.so: test/ndk_media_format_test.c src/luna_media_codec.h | $(BUILD_DIR)
	clang -target aarch64-linux-gnu -fPIC -shared -nostdlib -nostdlibinc -ffreestanding -O1 -fuse-ld=lld -Isrc \
	    -Wl,--unresolved-symbols=ignore-all -std=c11 -Wall -Wextra -Werror $< -o $@

$(BUILD_DIR)/ndk_media_format32.so: test/ndk_media_format_test.c src/luna_media_codec.h | $(BUILD_DIR)
	clang -target armv7a-linux-gnueabihf -mfloat-abi=softfp -fPIC -shared -nostdlib -nostdlibinc -ffreestanding -O1 -fuse-ld=lld -Isrc \
	    -Wl,--unresolved-symbols=ignore-all -std=c11 -Wall -Wextra -Werror $< -o $@

.PHONY: ndk-media-format-test
ndk-media-format-test: lunaria $(BUILD_DIR)/ndk_media_format64.so $(BUILD_DIR)/ndk_media_format32.so
	LUNARIA_PACKAGES=none python3 test/run_guest_results.py $(BUILD_DIR)/ndk_media_format64.so $(BUILD_DIR)/ndk_media_format32.so

.PHONY: media-format-test
media-format-test: $(BUILD_DIR)/media_format_test
	ASAN_OPTIONS=detect_leaks=0 $(BUILD_DIR)/media_format_test

$(BUILD_DIR)/media_format_test: test/media_format_test.c src/luna_media_codec.h src/lunaria_os.h | $(BUILD_DIR)
	$(CC) -std=c11 -D_GNU_SOURCE -g -O1 -Wall -Wextra -Werror -Wpedantic $(DVM_TEST_SAN) -Isrc \
	    test/media_format_test.c -ldl -lpthread -lm -o $@

test/test_webview_cdp: test/test_webview_cdp.c src/webview_cdp.c src/webview_cdp.h
	$(CC) -std=c11 -O2 -Wall -Wextra -Werror -Isrc \
	    test/test_webview_cdp.c src/webview_cdp.c -o $@

webview-cdp-test: test/test_webview_cdp
	./test/test_webview_cdp

.PHONY: webview-navigation-test
webview-navigation-test: lunaria
	python3 test/webview_navigation_test.py $(BUILD_DIR)

test/test_webview_cdp_host: test/test_webview_cdp_host.c src/webview_cdp.c src/webview_cdp.h
	$(CC) -std=c11 -O2 -Wall -Wextra -Werror -Isrc \
	    test/test_webview_cdp_host.c src/webview_cdp.c -o $@

test/test_binary128: test/binary128_test.cpp src/binary128.c src/binary128.h
	$(CC) -std=c11 -O2 -g -Isrc -c src/binary128.c -o test/binary128_c.o
	$(CXX) -std=c++20 -O2 -g -Isrc test/binary128_test.cpp test/binary128_c.o -o $@

binary128-test: test/test_binary128
	./test/test_binary128

test/test_os_event: test/os_event_test.c $(BUILD_DIR)/lunaria_os.o src/lunaria_os.h
	$(CC) -std=c11 -O2 $(CPPFLAGS) -Isrc test/os_event_test.c $(BUILD_DIR)/lunaria_os.o \
	    -Wl,-undefined,dynamic_lookup -lpthread -o $@

os-event-test: test/test_os_event
	./test/test_os_event

# Relink when dynarmic itself is rebuilt: it is linked in statically, so a
# fresh libdynarmic.a that nothing depends on leaves the old code in the
# binary.  This has to sit below the DYNARMIC_LIBS definition — make expands
# prerequisites as it reads the rule.
$(LUNARIA_BIN): $(DYNARMIC_LIBS)
# The same for the object that includes dynarmic's headers: the prerequisite on
# its own rule is read before DYNARMIC_LIB is defined, and expands to nothing.
$(BUILD_DIR)/arm_exec.o: $(DYNARMIC_LIB)

dynarmic-build: $(DYNARMIC_LIB)

.PHONY: keymap-test
.PHONY: ime-frame-test
ime-frame-test: test/ime_frame_test.c src/luna_ime.c src/luna_boot.h $(LUNA_UI_DIR)/luna-ui.h | $(BUILD_DIR)
	$(CC) -std=c11 $(OPTFLAGS) -D_GNU_SOURCE -Isrc -I$(LUNA_UI_DIR) $< -lpthread -o $(BUILD_DIR)/ime_frame_test
	$(BUILD_DIR)/ime_frame_test

.PHONY: qfkey-capture-test qfkey-frame-test qfkey-wait-test
qfkey-wait-test: test/qfkey_wait_test.c src/luna_qfkey.c src/luna_qfkey.h | $(BUILD_DIR)
	$(CC) -std=c11 $(OPTFLAGS) -D_GNU_SOURCE -ffunction-sections -fdata-sections -Isrc $< src/luna_qfkey.c $(UNITY_TEST_GC) -lpthread -o $(BUILD_DIR)/qfkey_wait_test
	$(BUILD_DIR)/qfkey_wait_test

qfkey-frame-test: test/qfkey_frame_test.c src/luna_qfkey.c src/luna_qfkey.h src/arm_exec.h | $(BUILD_DIR)
	$(CC) -std=c11 $(OPTFLAGS) -D_GNU_SOURCE -ffunction-sections -fdata-sections -Isrc $< $(UNITY_TEST_GC) -lEGL -lGLESv2 -lm -lpthread -o $(BUILD_DIR)/qfkey_frame_test
	EGL_PLATFORM=surfaceless $(BUILD_DIR)/qfkey_frame_test

qfkey-capture-test: test/qfkey_capture_test.c src/luna_qfkey.c src/luna_qfkey.h src/arm_exec.h | $(BUILD_DIR)
	$(CC) -std=c11 $(OPTFLAGS) -D_GNU_SOURCE -ffunction-sections -fdata-sections -Isrc $< $(UNITY_TEST_GC) -lEGL -lGLESv2 -lpthread -o $(BUILD_DIR)/qfkey_capture_test
	EGL_PLATFORM=surfaceless $(BUILD_DIR)/qfkey_capture_test

$(BUILD_DIR)/test_qfkey_input: test/qfkey_input_test.c src/luna_qfkey.c src/luna_qfkey.h src/arm_exec.h | $(BUILD_DIR)
	$(CC) -std=c11 $(OPTFLAGS) -D_GNU_SOURCE -Isrc test/qfkey_input_test.c src/luna_qfkey.c -lpthread -lm $(HOST_GL_LIBS) -o $@
.PHONY: qfkey-input-test
qfkey-input-test: $(BUILD_DIR)/test_qfkey_input
	python3 test/qfkey_input_test.py $(BUILD_DIR)/test_qfkey_input

test/test_keymap: test/keymap_test.c src/luna_input.c src/luna_boot.h
	$(CC) -std=c11 -g -Wall -Wextra -Werror -Isrc test/keymap_test.c src/luna_input.c -pthread -lm -o $@
keymap-test: test/test_keymap
	./test/test_keymap

.PHONY: motion-event-test
.PHONY: sched-quantum32-test
.PHONY: sched-quantum64-test
$(BUILD_DIR)/sched_quantum32_test.so: test/sched_quantum32_test.c | $(BUILD_DIR)
	clang -target armv7-linux-gnueabi -fPIC -shared -nostdlib -O2 -fuse-ld=lld -o $@ $<
sched-quantum32-test: lunaria $(BUILD_DIR)/sched_quantum32_test.so
	@timeout 30s ./lunaria $(BUILD_DIR)/sched_quantum32_test.so > $(BUILD_DIR)/sched_quantum32_test.log 2>&1; rg 'RESULT PASS' $(BUILD_DIR)/sched_quantum32_test.log
$(BUILD_DIR)/sched_quantum64_test.so: test/sched_quantum32_test.c | $(BUILD_DIR)
	clang -target aarch64-linux-gnu -fPIC -shared -nostdlib -O2 -fuse-ld=lld -o $@ $<
sched-quantum64-test: lunaria $(BUILD_DIR)/sched_quantum64_test.so
	@timeout 30s ./lunaria $(BUILD_DIR)/sched_quantum64_test.so > $(BUILD_DIR)/sched_quantum64_test.log 2>&1; rg 'RESULT PASS' $(BUILD_DIR)/sched_quantum64_test.log
.PHONY: libc-pages-test
$(BUILD_DIR)/libc-pages-test.so: test/libc_pages_test.c | $(BUILD_DIR)
	clang -target armv7-linux-gnueabi -fPIC -shared -nostdlib -O1 -fno-builtin -fuse-ld=lld -o $@ $<
libc-pages-test: lunaria $(BUILD_DIR)/libc-pages-test.so
	@rc=0; timeout 30s env ANDROID_PACKAGE_CODE_PATH="$(BUILD_DIR)" ANDROID_APK_FILE="$(BUILD_DIR)/libc-pages-test.so" ./lunaria $(BUILD_DIR)/libc-pages-test.so > $(BUILD_DIR)/libc-pages-test.log 2>&1 || rc=$$?; test $$rc -le 1
	grep 'RESULT PASS' $(BUILD_DIR)/libc-pages-test.log
test/libtimegm64.so: test/timegm_test.c src/jvm/jni.h
	$(ABI64_CC) $< -o $@
test/libtimegm32.so: test/timegm_test.c src/jvm/jni.h
	$(ABI32_ARM_CC) $< -o $@
timegm-test: lunaria test/libtimegm64.so test/libtimegm32.so
	@set -e; for so in test/libtimegm64.so test/libtimegm32.so; do \
	    log="$(BUILD_DIR)/timegm-$${so##*/}.log"; rc=0; \
	    env LUNARIA_TIMEZONE=America/New_York ./lunaria $$so > "$$log" 2>&1 || rc=$$?; test $$rc -le 1; \
	    grep 'RESULT PASS' "$$log"; \
	    ! grep 'FAIL:' "$$log"; done
.PHONY: timegm-test

$(BUILD_DIR)/uecompare-functions.so: test/ue_compare_test.c src/jvm/jni.h | $(BUILD_DIR)
	$(ABI64_CC) -Wl,--no-relax -DUE_COMPARE_LIBRARY $< -o $@
$(BUILD_DIR)/uecompare-test.so: test/ue_compare_test.c src/jvm/jni.h | $(BUILD_DIR)
	$(ABI64_CC) -DUE_COMPARE_LIBRARY_PATH='"$(BUILD_DIR)/uecompare-functions.so"' $< -o $@
$(BUILD_DIR)/code-hook-index-test: test/code_hook_index_test.c src/luna_util.h | $(BUILD_DIR)
	$(CC) -std=c11 -O2 -Wall -Wextra -Werror -Isrc $< -pthread -o $@

.PHONY: code-hook-index-test
code-hook-index-test: $(BUILD_DIR)/code-hook-index-test
	$<

$(BUILD_DIR)/multimap-chain-test: test/multimap_chain_test.c src/luna_util.h | $(BUILD_DIR)
	$(CC) -std=c11 -O2 -Wall -Wextra -Werror -Isrc $< -o $@
.PHONY: multimap-chain-test
multimap-chain-test: $(BUILD_DIR)/multimap-chain-test
	$<

.PHONY: ue-compare-test
ue-compare-test: lunaria code-hook-index-test multimap-chain-test $(BUILD_DIR)/uecompare-functions.so $(BUILD_DIR)/uecompare-test.so
	@env LUNARIA_CODE_HOOKS=0 python3 test/run_guest_results.py $(BUILD_DIR)/uecompare-test.so
	@env LUNARIA_CODE_HOOKS=1 LUNARIA_CODE_HOOKS_SHORT=1 python3 test/run_guest_results.py $(BUILD_DIR)/uecompare-test.so
	@env LUNARIA_CODE_HOOKS=1 LUNARIA_CODE_HOOKS_SHORT=1 LUNARIA_HOST_HOOKS=0 python3 test/run_guest_results.py $(BUILD_DIR)/uecompare-test.so
	@rg -q '\[hook\].*Stricmp' $(BUILD_DIR)/uecompare-test.out
	@rg -q '\[hook\].*Strnicmp' $(BUILD_DIR)/uecompare-test.out

$(eval $(call GUEST_ABI_TEST,random-family,test/random_family_test.c src/jvm/jni.h,$(ABI32_ARM_CC)))

.PHONY: random-family-test
$(BUILD_DIR)/policy-fixture/code/classes.dex: test/make_policy_fixture_dex.py test/make_dex.py
	python3 test/make_policy_fixture_dex.py $@

$(eval $(call GUEST_ABI_TEST,policy-fixture,test/strictmode_policy_test.c src/jvm/jni.h,$(ABI32_ARM_CC)))

.PHONY: strictmode-policy-test
$(BUILD_DIR)/receiver-fixture/code/classes.dex: test/make_result_receiver_dex.py test/make_dex.py
	python3 test/make_result_receiver_dex.py $@

$(eval $(call GUEST_ABI_TEST,receiver-fixture,test/result_receiver_test.c src/jvm/jni.h,$(ABI32_ARM_CC)))

.PHONY: result-receiver-test

$(eval $(call GUEST_ABI_TEST,account-parcel,test/account_parcel_test.c src/jvm/jni.h,$(ABI32_ARM_CC)))

GMS_TEST_CODE_PATH ?=

$(eval $(call GUEST_ABI_TEST,account-future,test/account_future_test.c src/jvm/jni.h,$(ABI32_ARM_CC)))

.PHONY: account-future-test
account-future-test: lunaria $(BUILD_DIR)/account-future64.so $(BUILD_DIR)/account-future32.so
	@test -n "$(GMS_TEST_CODE_PATH)" || { echo 'Set GMS_TEST_CODE_PATH to the extracted GMS APK directory'; exit 2; }
	@ANDROID_PACKAGE_CODE_PATH="$(GMS_TEST_CODE_PATH)" DISPLAY= python3 test/run_guest_results.py $(BUILD_DIR)/account-future64.so $(BUILD_DIR)/account-future32.so
.PHONY: account-parcel-test
account-parcel-test: lunaria $(BUILD_DIR)/account-parcel64.so $(BUILD_DIR)/account-parcel32.so
	@test -n "$(GMS_TEST_CODE_PATH)" || { echo 'Set GMS_TEST_CODE_PATH to the extracted GMS APK directory'; exit 2; }
	@ANDROID_PACKAGE_CODE_PATH="$(GMS_TEST_CODE_PATH)" DISPLAY= python3 test/run_guest_results.py $(BUILD_DIR)/account-parcel64.so $(BUILD_DIR)/account-parcel32.so

$(eval $(call GUEST_ABI_TEST,provider-registry,test/security_provider_registry_test.c src/jvm/jni.h,$(ABI32_ARM_CC)))

.PHONY: security-provider-registry-test
security-provider-registry-test: lunaria $(BUILD_DIR)/receiver-fixture/code/classes.dex $(BUILD_DIR)/provider-registry64.so $(BUILD_DIR)/provider-registry32.so
	@ANDROID_PACKAGE_CODE_PATH="$(BUILD_DIR)/receiver-fixture/code" DISPLAY= python3 test/run_guest_results.py $(BUILD_DIR)/provider-registry64.so $(BUILD_DIR)/provider-registry32.so
result-receiver-test: lunaria $(BUILD_DIR)/receiver-fixture/code/classes.dex $(BUILD_DIR)/receiver-fixture64.so $(BUILD_DIR)/receiver-fixture32.so
	@ANDROID_PACKAGE_CODE_PATH="$(BUILD_DIR)/receiver-fixture/code" DISPLAY= python3 test/run_guest_results.py $(BUILD_DIR)/receiver-fixture64.so $(BUILD_DIR)/receiver-fixture32.so
strictmode-policy-test: lunaria $(BUILD_DIR)/policy-fixture/code/classes.dex $(BUILD_DIR)/policy-fixture64.so $(BUILD_DIR)/policy-fixture32.so
	@ANDROID_PACKAGE_CODE_PATH="$(BUILD_DIR)/policy-fixture/code" DISPLAY= python3 test/run_guest_results.py $(BUILD_DIR)/policy-fixture64.so $(BUILD_DIR)/policy-fixture32.so
$(BUILD_DIR)/random-family/code/classes.dex: test/dvm_test.dex
	mkdir -p $(@D)
	cp $< $@
random-family-test: lunaria $(BUILD_DIR)/random-family/code/classes.dex $(BUILD_DIR)/random-family64.so $(BUILD_DIR)/random-family32.so
	@ANDROID_PACKAGE_CODE_PATH="$(BUILD_DIR)/random-family/code" python3 test/run_guest_results.py $(BUILD_DIR)/random-family64.so $(BUILD_DIR)/random-family32.so
.PHONY: prng31-test
prng31-test: test/prng31_test.c src/arm_exec.h src/jvm/jvm.h | $(BUILD_DIR)
	$(CC) -std=c11 -O1 -g -Wall -Wextra -Werror -fsanitize=undefined $< -o $(BUILD_DIR)/test_prng31
	$(BUILD_DIR)/test_prng31
test/libsession64.so: test/session_test.c src/jvm/jni.h
	$(ABI64_CC) $< -o $@
test/libsession32.so: test/session_test.c src/jvm/jni.h
	$(ABI32_ARM_CC) -fomit-frame-pointer $< -o $@
session-test: lunaria test/libsession64.so test/libsession32.so
	@set -e; for so in test/libsession64.so test/libsession32.so; do \
	    log="$(BUILD_DIR)/session-$${so##*/}.log"; rc=0; \
	    ./lunaria $$so > "$$log" 2>&1 || rc=$$?; test $$rc -le 1; \
	    grep 'RESULT PASS' "$$log"; ! grep 'FAIL:' "$$log"; done
.PHONY: session-test
test/test_motion_event: test/motion_event_test.c test/dvm_host_fixture.c runtime/libjvm.so $(LUNA_OS_OBJ)
	$(CC) -std=c11 -g -O1 -D_GNU_SOURCE $(CPPFLAGS) -Isrc $(HOST_EXPORT) \
	    test/motion_event_test.c test/dvm_host_fixture.c runtime/libjvm.so $(LUNA_OS_OBJ) \
	    -Wl,-rpath,'$$ORIGIN/../runtime' $(HOST_WINDOW_LIBS) $(HOST_AUDIO_LIBS) $(HOST_SYSTEM_DL_LIBS) -o $@
test/abi_pkg/classes2.dex: test/dvm_test.dex
	@mkdir -p test/abi_pkg
	cp $< $@
motion-event-test: test/test_motion_event test/abi_pkg/classes.dex test/abi_pkg/classes2.dex
	ANDROID_PACKAGE_CODE_PATH="$(abspath test/abi_pkg)" ./test/test_motion_event

test/libkeymapguest.so: test/keymap_guest_test.c src/jvm/jni.h
	$(ABI64_CC) $< -o $@

test/libkeymapndk.so: test/keymap_guest_test.c src/jvm/jni.h
	$(ABI64_CC) -DNDK_INPUT_TEST $< -o $@

.PHONY: keymap-smoke-test
keymap-smoke-test: lunaria test/libkeymapguest.so test/libkeymapndk.so
	python3 test/keymap_smoke.py


ifeq ($(LUNA_OS_NAME),Linux)
.PHONY: ios-gles-dispatch-test
ios-gles-dispatch-test: test/ios_gles_dispatch_test.c src/ios_gles.c src/ios_host.h src/ios_gles_table.h src/luna_boot.h | $(BUILD_DIR)
	$(CC) -std=c11 $(OPTFLAGS) -ffunction-sections -fdata-sections -Isrc $< $(UNITY_TEST_GC) -lEGL -lGLESv2 -lz -o $(BUILD_DIR)/ios_gles_dispatch_test
	EGL_PLATFORM=surfaceless $(BUILD_DIR)/ios_gles_dispatch_test

.PHONY: ios-format-test
ios-format-test: test/ios_format_test.c src/ios_host.c src/ios_host.h src/ios_objc.h src/lunaria_os.h | $(BUILD_DIR)
	$(CC) -std=c11 $(OPTFLAGS) -ffunction-sections -fdata-sections -Isrc $< $(UNITY_TEST_GC) -lm -o $(BUILD_DIR)/ios_format_test
	$(BUILD_DIR)/ios_format_test

.PHONY: ios-string-test
ios-string-test: test/ios_string_test.c src/ios_foundation.c src/luna_unicode.h src/ios_host.h src/ios_objc.h src/lunaria_os.h | $(BUILD_DIR)
	$(CC) -std=c11 $(OPTFLAGS) -ffunction-sections -fdata-sections -Isrc $(IOS_PLIST_DATE_FLAGS) $(IOS_PLIST_COMPAT_FLAGS) $(IOS_CPPFLAGS) $< $(UNITY_TEST_GC) $(IOS_LIBS) -o $(BUILD_DIR)/ios_string_test
	$(BUILD_DIR)/ios_string_test 32
	$(BUILD_DIR)/ios_string_test 64

.PHONY: ios-macho-test
ios-macho-test: test/ios_macho_test.c src/ios_macho.c $(BUILD_DIR)/ios_libcpp64.inc | $(BUILD_DIR)
	$(CC) -std=c11 $(OPTFLAGS) -ffunction-sections -fdata-sections -Isrc -I$(BUILD_DIR) $(IOS_PLIST_COMPAT_FLAGS) $(IOS_CPPFLAGS) $< $(UNITY_TEST_GC) -lm -o $(BUILD_DIR)/ios_macho_test
	$(BUILD_DIR)/ios_macho_test

.PHONY: ios-objc-test
ios-objc-test: test/ios_objc_test.c src/ios_objc.c src/ios_objc.h src/ios_host.h | $(BUILD_DIR)
	$(CC) -std=c11 $(OPTFLAGS) -ffunction-sections -fdata-sections -Isrc $< $(UNITY_TEST_GC) -o $(BUILD_DIR)/ios_objc_test
	$(BUILD_DIR)/ios_objc_test 32
	$(BUILD_DIR)/ios_objc_test 64

.PHONY: ios-msl-test
ios-msl-test: test/ios_msl_test.c src/ios_metal_gl.c src/ios_metal.h src/luna_boot.h src/lunaria_os.h | $(BUILD_DIR)
	$(CC) -std=c11 $(OPTFLAGS) -ffunction-sections -fdata-sections -Isrc $< $(UNITY_TEST_GC) -lm -o $(BUILD_DIR)/ios_msl_test
	$(BUILD_DIR)/ios_msl_test

.PHONY: ios-pvrtc-test
ios-pvrtc-test: test/ios_pvrtc_test.c src/ios_metal.h | $(BUILD_DIR)
	$(CC) -std=c11 $(OPTFLAGS) -Isrc $< -lm -o $(BUILD_DIR)/ios_pvrtc_test
	$(BUILD_DIR)/ios_pvrtc_test

.PHONY: ios-vertex-test
ios-vertex-test: test/ios_vertex_test.c src/ios_gles1.c src/ios_host.h src/ios_metal.h src/ios_objc.h | $(BUILD_DIR)
	$(CC) -std=c11 $(OPTFLAGS) -ffunction-sections -fdata-sections -Isrc $< $(UNITY_TEST_GC) -lEGL -lGLESv2 -lm -o $(BUILD_DIR)/ios_vertex_test
	EGL_PLATFORM=surfaceless $(BUILD_DIR)/ios_vertex_test

.PHONY: ios-gl-thread-test
ios-gl-thread-test: test/ios_gl_thread_test.c src/ios_metal_gl.c src/ios_metal.h | $(BUILD_DIR)
	$(CC) -std=c11 $(OPTFLAGS) -ffunction-sections -fdata-sections -Isrc $< $(UNITY_TEST_GC) -lEGL -lGLESv2 -lm -pthread -o $(BUILD_DIR)/ios_gl_thread_test
	EGL_PLATFORM=surfaceless $(BUILD_DIR)/ios_gl_thread_test
	$(BUILD_DIR)/ios_gl_thread_test fail
	EGL_PLATFORM=surfaceless $(BUILD_DIR)/ios_gl_thread_test bind

.PHONY: ios-texture-test
ios-texture-test: test/ios_texture_test.c src/ios_metal_gl.c src/ios_metal.h src/luna_boot.h src/lunaria_os.h | $(BUILD_DIR)
	$(CC) -std=c11 $(OPTFLAGS) -ffunction-sections -fdata-sections -Isrc $< -Wl,--gc-sections -lEGL -lGLESv2 -lm -o $(BUILD_DIR)/ios_texture_test
	EGL_PLATFORM=surfaceless $(BUILD_DIR)/ios_texture_test

.PHONY: compositor-pixels-test
compositor-pixels-test: test/compositor_pixels_test.c src/luna_compositor.c src/luna_boot.h src/luna_qfkey.h src/lunaria_os.h | $(BUILD_DIR)
	$(CC) -std=c11 $(OPTFLAGS) -D_GNU_SOURCE -ffunction-sections -fdata-sections -Isrc $< $(UNITY_TEST_GC) -lEGL -lGLESv2 -lpthread -lz -o $(BUILD_DIR)/compositor_pixels_test
	EGL_PLATFORM=surfaceless $(BUILD_DIR)/compositor_pixels_test

.PHONY: gl-snapshot-test
gl-snapshot-test: test/gl_snapshot_test.c src/ios_gles.c src/luna_boot.h src/ios_host.h src/ios_gles_table.h | $(BUILD_DIR)
	$(CC) -std=c11 $(OPTFLAGS) -ffunction-sections -fdata-sections -c src/ios_gles.c -o $(BUILD_DIR)/gl_snapshot_gles.o
	$(CC) -std=c11 $(OPTFLAGS) -Wall -Wextra -Werror $< $(BUILD_DIR)/gl_snapshot_gles.o $(UNITY_TEST_GC) -lEGL -lGLESv2 -lz -o $(BUILD_DIR)/gl_snapshot_test
	EGL_PLATFORM=surfaceless $(BUILD_DIR)/gl_snapshot_test $(BUILD_DIR)/snapshot.ppm

.PHONY: ios-layout-test
ios-layout-test: test/ios_layout_test.c src/ios_uikit.c src/ios_host.h src/ios_objc.h | $(BUILD_DIR)
	$(CC) -std=c11 $(OPTFLAGS) -ffunction-sections -fdata-sections -Isrc $(IOS_PLIST_DATE_FLAGS) $(IOS_PLIST_COMPAT_FLAGS) $(IOS_CPPFLAGS) $< $(UNITY_TEST_GC) $(IOS_LIBS) -lm -o $(BUILD_DIR)/ios_layout_test
	$(BUILD_DIR)/ios_layout_test

.PHONY: ios-mixer-test
ios-mixer-test: test/ios_mixer_test.c src/ios_audio.c src/ios_host.h src/ios_objc.h src/thirdparty/cats_mpeg_audio.h | $(BUILD_DIR)
	$(CC) -std=c11 $(OPTFLAGS) -ffunction-sections -fdata-sections -Isrc $< -Wl,--gc-sections -lm $(HOST_AUDIO_LIBS) -o $(BUILD_DIR)/ios_mixer_test
	$(BUILD_DIR)/ios_mixer_test

.PHONY: audio-clock-test
test/test_audio_clock: test/audio_clock_test.c $(LUNA_OS_OBJ) src/lunaria_os.h
	$(CC) -std=c11 $(OPTFLAGS) $(CPPFLAGS) test/audio_clock_test.c $(LUNA_OS_OBJ) \
	    $(HOST_AUDIO_LIBS) $(HOST_WINDOW_LIBS) -pthread -o $@
audio-clock-test: test/test_audio_clock
	./test/test_audio_clock null
	./test/test_audio_clock off
endif

HOST_TEST_EXE_SUFFIX = $(if $(filter src/lunaria_windows.c,$(LUNA_OS_SRC)),.exe)
HOST_MEMORY_TEST = $(BUILD_DIR)/test_host_memory$(HOST_TEST_EXE_SUFFIX)
ifneq (,$(filter src/lunaria_windows.c,$(LUNA_OS_SRC)))
HOST_OS_TEST_LIBS = $(HOST_NATIVE_LIBS)
endif
$(HOST_MEMORY_TEST): test/host_memory_test.c src/lunaria_os.h src/arm.h $(LUNA_OS_OBJ) $(BUILD_DIR)/arm.o
	$(CC) $(CFLAGS) $(CPPFLAGS) -D_GNU_SOURCE test/host_memory_test.c $(LUNA_OS_OBJ) $(BUILD_DIR)/arm.o \
	    $(HOST_WINDOW_LIBS) $(HOST_AUDIO_LIBS) $(HOST_SYSTEM_DL_LIBS) \
	    $(HOST_CHARSET_LIBS) $(HOST_OS_TEST_LIBS) -lpthread -o $@
host-memory-test: $(HOST_MEMORY_TEST)
	$(HOST_MEMORY_TEST)
.PHONY: host-memory-test

HOST_SOCKET_TEST = $(BUILD_DIR)/test_host_socket$(HOST_TEST_EXE_SUFFIX)
$(HOST_SOCKET_TEST): test/host_socket_test.c src/lunaria_os.h $(LUNA_OS_OBJ)
	$(CC) $(CFLAGS) $(CPPFLAGS) -D_GNU_SOURCE test/host_socket_test.c $(LUNA_OS_OBJ) \
	    $(HOST_WINDOW_LIBS) $(HOST_AUDIO_LIBS) $(HOST_SYSTEM_DL_LIBS) \
	    $(HOST_CHARSET_LIBS) $(HOST_OS_TEST_LIBS) -lpthread -o $@
host-socket-test: $(HOST_SOCKET_TEST)
	$(HOST_SOCKET_TEST)
.PHONY: host-socket-test

HOST_TIMER_TEST = $(BUILD_DIR)/test_host_timer$(HOST_TEST_EXE_SUFFIX)
$(HOST_TIMER_TEST): test/host_timer_test.c src/lunaria_os.h $(LUNA_OS_OBJ)
	$(CC) $(CFLAGS) $(CPPFLAGS) -D_GNU_SOURCE test/host_timer_test.c $(LUNA_OS_OBJ) \
	    $(HOST_WINDOW_LIBS) $(HOST_AUDIO_LIBS) $(HOST_SYSTEM_DL_LIBS) \
	    $(HOST_CHARSET_LIBS) $(HOST_OS_TEST_LIBS) -lpthread -o $@
host-timer-test: $(HOST_TIMER_TEST)
	$(HOST_TIMER_TEST)
.PHONY: host-timer-test

HOST_ELF_TEST = $(BUILD_DIR)/test_host_elf_segments$(HOST_TEST_EXE_SUFFIX)
HOST_ELF_TEST_SRC = src/linker/dlfcn.c
$(HOST_ELF_TEST): test/host_elf_segments_test.c src/linker/linker.c src/linker/linker.h \
                 src/linker/linker_debug.h src/lunaria_os.h $(HOST_ELF_TEST_SRC) $(LUNA_OS_OBJ)
	$(CC) $(CFLAGS) $(CPPFLAGS) -D_GNU_SOURCE -DLINKER_DEBUG=0 -DRUNTIMEPATH='"runtime"' \
	    -Wno-incompatible-pointer-types test/host_elf_segments_test.c $(HOST_ELF_TEST_SRC) $(LUNA_OS_OBJ) \
	    $(HOST_WINDOW_LIBS) $(HOST_AUDIO_LIBS) $(HOST_SYSTEM_DL_LIBS) \
	    $(HOST_CHARSET_LIBS) $(HOST_OS_TEST_LIBS) -lpthread -o $@
host-elf-test: $(HOST_ELF_TEST)
	$(HOST_ELF_TEST)
.PHONY: host-elf-test

HOST_FILE_TEST = $(BUILD_DIR)/test_host_file$(HOST_TEST_EXE_SUFFIX)
$(HOST_FILE_TEST): test/host_file_test.c src/lunaria_os.h $(LUNA_OS_OBJ)
	$(CC) $(CFLAGS) $(CPPFLAGS) -D_GNU_SOURCE test/host_file_test.c $(LUNA_OS_OBJ) \
	    $(HOST_WINDOW_LIBS) $(HOST_AUDIO_LIBS) $(HOST_SYSTEM_DL_LIBS) \
	    $(HOST_CHARSET_LIBS) $(HOST_OS_TEST_LIBS) -lpthread -o $@
host-file-test: $(HOST_FILE_TEST)
	$(HOST_FILE_TEST)
.PHONY: host-file-test

$(BUILD_DIR)/luna_host.o: src/luna_host.c src/lunaria_os.h | $(BUILD_DIR)
	$(CC) -std=c11 $(OPTFLAGS) -D_GNU_SOURCE -fPIC $(CPPFLAGS) -c $< -o $@

.PHONY: fd-monitor-test
.PHONY: libgen-test
test/liblibgentest64.so: test/libgen_test.c
	clang -target aarch64-linux-gnu -fPIC -shared -nostdlib -fno-builtin -O1 -fuse-ld=lld -o $@ $<
test/liblibgentest32.so: test/libgen_test.c
	clang -target armv7a-linux-gnueabi -fPIC -shared -nostdlib -fno-builtin -O1 -fuse-ld=lld -o $@ $<
libgen-test: lunaria test/liblibgentest64.so test/liblibgentest32.so
	@rc=0; for so in test/liblibgentest64.so test/liblibgentest32.so; do \
	    LD_LIBRARY_PATH="$(PWD):$(PWD)/runtime" ./lunaria $$so > .libgentest.out 2>&1; \
	    grep 'libgentest' .libgentest.out; \
	    grep -q 'RESULT PASS' .libgentest.out || rc=1; \
	done; exit $$rc
fd-monitor-test: test/test_fd_monitor
	./test/test_fd_monitor

test/test_fd_monitor: test/fd_monitor_test.c src/luna_host.c src/lunaria_os.h
	$(CC) -std=c11 $(OPTFLAGS) -D_GNU_SOURCE $(CPPFLAGS) -Isrc test/fd_monitor_test.c src/luna_host.c $(HOST_GL_LIBS) -pthread -o $@

.PHONY: elf-needed-test
elf-needed-test: test/elf_needed_test.c src/linker64.h | $(BUILD_DIR)
	$(CC) -std=c11 -D_GNU_SOURCE $(OPTFLAGS) $(CPPFLAGS) -Isrc $< -o $(BUILD_DIR)/elf_needed_test
	$(BUILD_DIR)/elf_needed_test

.PHONY: svc-history-test
svc-history-test: test/svc_history_test.c src/arm.h | $(BUILD_DIR)
	$(CC) -std=c11 $(OPTFLAGS) -Wall -Wextra -Werror -Isrc $< -o $(BUILD_DIR)/svc_history_test
	$(BUILD_DIR)/svc_history_test

.PHONY: run-queue-test
run-queue-test: test/test_run_queue
	./test/test_run_queue

test/test_run_queue: test/run_queue_test.c src/lunaria_os.h
	$(CC) -std=c11 -D_GNU_SOURCE -O2 -Wall -Wextra -Isrc $< -o $@

.PHONY: deadline-heap-test
deadline-heap-test: test/test_deadline_heap
	./test/test_deadline_heap

test/test_deadline_heap: test/deadline_heap_test.c src/lunaria_os.h
	$(CC) -std=c11 -D_GNU_SOURCE -O2 -Wall -Wextra -Werror -Isrc $< -o $@

DES_CBC_TEST = $(BUILD_DIR)/test_des_cbc$(HOST_TEST_EXE_SUFFIX)
$(DES_CBC_TEST): test/des_cbc_test.c src/luna_util.h | $(BUILD_DIR)
	$(CC) -std=c11 -O2 -Wall -Wextra -Werror $(CPPFLAGS) $< -pthread $(HOST_CRYPTO_LIBS) -o $@
.PHONY: des-cbc-test
des-cbc-test: $(DES_CBC_TEST)
	$(DES_CBC_TEST)

CSV_FIELD_TEST = $(BUILD_DIR)/test_csv_field$(HOST_TEST_EXE_SUFFIX)
$(CSV_FIELD_TEST): test/csv_field_test.c src/luna_util.h | $(BUILD_DIR)
	$(CC) -std=c11 -O2 -Wall -Wextra -Werror -Isrc $< -o $@
csv-field-test: $(CSV_FIELD_TEST)
	$(CSV_FIELD_TEST)
.PHONY: csv-field-test

SCAN_BYTES_TEST = $(BUILD_DIR)/test_scan_bytes$(HOST_TEST_EXE_SUFFIX)
$(SCAN_BYTES_TEST): test/scan_bytes_test.c src/luna_util.h | $(BUILD_DIR)
	$(CC) -std=c11 -O2 -Wall -Wextra -Werror -Isrc $< -o $@
scan-bytes-test: $(SCAN_BYTES_TEST)
	$(SCAN_BYTES_TEST)
.PHONY: scan-bytes-test

UTF16_COMPARE_TEST = $(BUILD_DIR)/test_utf16_compare$(HOST_TEST_EXE_SUFFIX)
$(UTF16_COMPARE_TEST): test/utf16_compare_test.c src/luna_util.h | $(BUILD_DIR)
	$(CC) -std=c11 -O2 -Wall -Wextra -Werror -Isrc $< -o $@
utf16-compare-test: $(UTF16_COMPARE_TEST)
	$(UTF16_COMPARE_TEST)
.PHONY: utf16-compare-test

HOST_PATTERN_TEST = $(BUILD_DIR)/test_host_pattern$(HOST_TEST_EXE_SUFFIX)
$(HOST_PATTERN_TEST): test/host_pattern_test.c src/lunaria_os.h src/luna_unicode.c | $(BUILD_DIR)
	$(CC) $(CFLAGS) $(CPPFLAGS) -D_GNU_SOURCE $< src/luna_unicode.c $(HOST_CHARSET_LIBS) -o $@
host-pattern-test: $(HOST_PATTERN_TEST)
	$(HOST_PATTERN_TEST)
.PHONY: host-pattern-test

$(BUILD_DIR)/apk.o: src/apk.c src/luna_vm.h src/jvm/jvm.h src/jvm/jni.h src/lunaria_file.h src/luna_boot.h src/lunaria_os.h src/dvm/dvm_lib.h | $(BUILD_DIR)
	$(CC) $(CFLAGS) $(CPPFLAGS) -D_GNU_SOURCE -c $< -o $@

.PHONY: unicode-test apk-launcher-test
$(BUILD_DIR)/test_unicode: test/unicode_test.c src/luna_unicode.c src/luna_unicode.h src/lunaria_os.h src/unicode/character_data.h src/unicode/bidi_data.h src/unicode/break_data.h | $(BUILD_DIR)
	$(CC) -std=c11 -D_GNU_SOURCE $(CPPFLAGS) test/unicode_test.c src/luna_unicode.c -o $@
unicode-test: $(BUILD_DIR)/test_unicode
	$(BUILD_DIR)/test_unicode
$(BUILD_DIR)/test_unicode_breaks: test/unicode_break_test.c src/luna_unicode.c src/luna_unicode.h src/lunaria_os.h src/unicode/character_data.h src/unicode/bidi_data.h src/unicode/break_data.h | $(BUILD_DIR)
	$(CC) -std=c11 -g -O1 -Wall -Wextra -D_GNU_SOURCE $(CPPFLAGS) $(DVM_TEST_SAN) test/unicode_break_test.c src/luna_unicode.c -o $@
unicode-break-test: $(BUILD_DIR)/test_unicode_breaks
	$(BUILD_DIR)/test_unicode_breaks
.PHONY: unicode-break-test
$(BUILD_DIR)/test_calendar: test/calendar_test.c src/dvm/calendar.c src/dvm/dvm_lib.h | $(BUILD_DIR)
	$(CC) -std=c11 -g -O1 -Wall -Wextra -Werror -Isrc $(DVM_TEST_SAN) test/calendar_test.c src/dvm/calendar.c -o $@
calendar-test: $(BUILD_DIR)/test_calendar
	python3 test/calendar_oracle.py $(BUILD_DIR)/calendar-oracle.txt
	$(BUILD_DIR)/test_calendar $(BUILD_DIR)/calendar-oracle.txt
.PHONY: calendar-test
.PHONY: launcher-config-test
launcher-config-test: | $(BUILD_DIR)
	$(CC) -std=c11 -D_GNU_SOURCE -O1 -ffunction-sections -fdata-sections $(CPPFLAGS) -Isrc test/launcher_config_test.c src/lunaria_file.c $(UNITY_TEST_GC) -o $(BUILD_DIR)/launcher_config_test
	$(BUILD_DIR)/launcher_config_test

apk-launcher-test: $(LUNARIA_BIN)
	python3 test/apk_launcher_test.py ./$(LUNARIA_BIN)

# The package store alone: --install, start by name, update, uninstall.
.PHONY: installed-app-test
installed-app-test: $(LUNARIA_BIN)
	python3 test/apk_launcher_test.py ./$(LUNARIA_BIN) --installed

.PHONY: ipa-unpack-test
ipa-unpack-test: $(LUNARIA_BIN)
	python3 test/ipa_unpack_test.py ./$(LUNARIA_BIN)

.PHONY: cross-worlds-default-test
cross-worlds-default-test: $(LUNARIA_BIN)
	python3 test/apk_launcher_test.py ./$(LUNARIA_BIN) --cross-worlds-default

$(BUILD_DIR)/test_apkpure: test/apkpure_test.c src/apkpure.c src/luna_boot.h src/dvm/dvm_net.h $(LUNA_OS_OBJ)
	$(CC) -std=c11 -D_GNU_SOURCE -g -O1 -Wall -Wextra $(CPPFLAGS) $(DVM_TEST_SAN) -Isrc \
	    test/apkpure_test.c src/apkpure.c $(LUNA_OS_OBJ) -Wl,-rpath,$(abspath .deps/lib) $(HOST_SYSTEM_DL_LIBS) $(HOST_NATIVE_LIBS) $(HOST_WINDOW_LIBS) $(HOST_AUDIO_LIBS) $(HOST_GL_LIBS) -lm -o $@
.PHONY: apkpure-test
apkpure-test: $(BUILD_DIR)/test_apkpure
	python3 test/apkpure_test.py $(BUILD_DIR)/test_apkpure

# Optional UI fixture: run with --launcher <private cache directory> under Xvfb.
test/test_apkpure_launcher: test/boot_card_test.c test/apkpure_launcher_transport.c src/apkpure.c src/luna_unicode.c $(BUILD_DIR)/luna_boot.o $(BUILD_DIR)/luna_overlay.o $(BUILD_DIR)/luna_input.o $(BUILD_DIR)/luna_ime.o $(BUILD_DIR)/luna_qfkey.o $(LUNA_OS_OBJ)
	$(CC) -std=c11 -D_GNU_SOURCE -O1 -g $(CPPFLAGS) -Isrc test/boot_card_test.c test/apkpure_launcher_transport.c src/apkpure.c src/luna_unicode.c \
	    $(BUILD_DIR)/luna_boot.o $(BUILD_DIR)/luna_overlay.o $(BUILD_DIR)/luna_input.o $(BUILD_DIR)/luna_ime.o $(BUILD_DIR)/luna_qfkey.o $(LUNA_OS_OBJ) \
	    $(HOST_GL_LIBS) $(HOST_WINDOW_LIBS) $(HOST_AUDIO_LIBS) $(HOST_SYSTEM_DL_LIBS) $(HOST_Z_LIBS) -lm -o $@

.PHONY: wformat-test
$(eval $(call GUEST_ABI_TEST,asprintf,test/asprintf_test.c,$(ABI32_CC)))
.PHONY: asprintf-test
asprintf-test: lunaria $(BUILD_DIR)/asprintf32.so $(BUILD_DIR)/asprintf64.so
	python3 test/run_guest_results.py $(BUILD_DIR)/asprintf32.so $(BUILD_DIR)/asprintf64.so

test/libwformattest64.so: test/wformat_test.c
	clang -target aarch64-linux-gnu -fPIC -shared -nostdlib -fno-builtin -O1 -fuse-ld=lld -o $@ $<
test/libwformattest32.so: test/wformat_test.c
	clang -target armv7a-linux-gnueabi -fPIC -shared -nostdlib -fno-builtin -O1 -fuse-ld=lld -o $@ $<
wformat-test: lunaria test/libwformattest64.so test/libwformattest32.so
	@rc=0; for so in test/libwformattest64.so test/libwformattest32.so; do \
	    LD_LIBRARY_PATH="$(PWD):$(PWD)/runtime" ./lunaria $$so > .wformattest.out 2>&1; \
	    grep 'wformattest' .wformattest.out; \
	    grep -q 'RESULT PASS' .wformattest.out || rc=1; \
	done; exit $$rc

$(eval $(call GUEST_ABI_TEST,timerfd,test/timerfd_test.c,$(ABI32_CC)))

$(eval $(call GUEST_ABI_TEST,cond-timeout,test/cond_timeout_test.c,$(ABI32_CC)))

.PHONY: timerfd-test cond-timeout-test
$(BUILD_DIR)/disk-wait64.so: test/disk_wait_test.c | $(BUILD_DIR)
	$(ABI64_CC) -o $@ $<
$(BUILD_DIR)/disk-wait-host.so: test/disk_wait_host.c | $(BUILD_DIR)
	$(CC) -shared -fPIC -O2 -o $@ $< -ldl
.PHONY: disk-wait-test
disk-wait-test: lunaria $(BUILD_DIR)/disk-wait64.so $(BUILD_DIR)/disk-wait-host.so
	@timeout -k 2s 15s env LD_PRELOAD=$(abspath $(BUILD_DIR)/disk-wait-host.so) \
	    LUNARIA_A64_ENGINES=4 LUNARIA_A64_SELF_SCHED=1 \
	    ./lunaria $(BUILD_DIR)/disk-wait64.so > $(BUILD_DIR)/disk-wait.out 2>&1; \
	grep 'disk-wait.*RESULT' $(BUILD_DIR)/disk-wait.out; \
	grep -q 'RESULT PASS' $(BUILD_DIR)/disk-wait.out && ! grep -q 'RESULT FAIL' $(BUILD_DIR)/disk-wait.out
$(BUILD_DIR)/gtod64.so: test/gtod_test.c | $(BUILD_DIR)
	$(ABI64_CC) -o $@ $<
.PHONY: gtod-test
gtod-test: lunaria $(BUILD_DIR)/gtod64.so
	@timeout -k 2s 15s env LUNARIA_SYSLIB_DIR=$(abspath syslib-arm64) ./lunaria $(BUILD_DIR)/gtod64.so > $(BUILD_DIR)/gtod.out 2>&1; \
	grep 'gtod.*RESULT' $(BUILD_DIR)/gtod.out; \
	grep -q 'RESULT PASS' $(BUILD_DIR)/gtod.out
$(BUILD_DIR)/host-wait64.so: test/host_wait_test.c | $(BUILD_DIR)
	$(ABI64_CC) -o $@ $<
.PHONY: host-wait-test
host-wait-test: lunaria $(BUILD_DIR)/host-wait64.so
	@timeout -k 2s 15s env LUNARIA_A64_ENGINES=4 LUNARIA_A64_SELF_SCHED=1 \
	    ./lunaria $(BUILD_DIR)/host-wait64.so > $(BUILD_DIR)/host-wait.out 2>&1; \
	grep 'host-wait.*RESULT' $(BUILD_DIR)/host-wait.out; \
	grep -q 'RESULT PASS' $(BUILD_DIR)/host-wait.out && ! grep -q 'FAIL:' $(BUILD_DIR)/host-wait.out
timerfd-test: lunaria $(BUILD_DIR)/timerfd64.so $(BUILD_DIR)/timerfd32.so
	@rc=0; for abi in 64 32; do \
	    timeout -k 2s 15s ./lunaria $(BUILD_DIR)/timerfd$$abi.so > $(BUILD_DIR)/timerfd$$abi.out 2>&1; \
	    grep 'timerfd.*RESULT' $(BUILD_DIR)/timerfd$$abi.out; \
	    grep -q 'RESULT PASS' $(BUILD_DIR)/timerfd$$abi.out && ! grep -q 'RESULT FAIL' $(BUILD_DIR)/timerfd$$abi.out || rc=1; \
	done; exit $$rc
cond-timeout-test: lunaria $(BUILD_DIR)/cond-timeout64.so $(BUILD_DIR)/cond-timeout32.so
	@rc=0; for abi in 64 32; do \
	    timeout -k 2s 15s ./lunaria $(BUILD_DIR)/cond-timeout$$abi.so > $(BUILD_DIR)/cond-timeout$$abi.out 2>&1; \
	    grep 'cond-timeout.*RESULT' $(BUILD_DIR)/cond-timeout$$abi.out; \
	    grep -q 'RESULT PASS' $(BUILD_DIR)/cond-timeout$$abi.out && ! grep -q 'RESULT FAIL' $(BUILD_DIR)/cond-timeout$$abi.out || rc=1; \
	done; exit $$rc

$(BUILD_DIR)/sched-fair64.so: test/sched_fair_test.c | $(BUILD_DIR)
	$(ABI64_CC) -o $@ $<
.PHONY: sched-fair-test
sched-fair-test: lunaria $(BUILD_DIR)/sched-fair64.so
	@rc=0; for engines in 4 8; do \
	    timeout -k 2s 15s env LUNARIA_A64_ENGINES=$$engines LUNARIA_A64_SELF_SCHED=1 \
	        ./lunaria $(BUILD_DIR)/sched-fair64.so > $(BUILD_DIR)/sched-fair-$$engines.out 2>&1; \
	    grep 'sched-fair.*RESULT' $(BUILD_DIR)/sched-fair-$$engines.out; \
	    grep -q 'RESULT PASS' $(BUILD_DIR)/sched-fair-$$engines.out && \
	        ! grep -q 'RESULT FAIL' $(BUILD_DIR)/sched-fair-$$engines.out || rc=1; \
	done; exit $$rc

$(eval $(call GUEST_ABI_TEST,mutex-timed,test/mutex_timed_test.c,$(ABI32_CC),-std=c11))

.PHONY: mutex-timed-test
mutex-timed-test: lunaria $(BUILD_DIR)/mutex-timed64.so $(BUILD_DIR)/mutex-timed32.so
	@python3 test/run_guest_results.py $(BUILD_DIR)/mutex-timed64.so $(BUILD_DIR)/mutex-timed32.so
$(eval $(call GUEST_ABI_TEST,cmsg,test/cmsg_test.c,$(ABI32_CC)))

.PHONY: cmsg-test
cmsg-test: lunaria $(BUILD_DIR)/cmsg64.so $(BUILD_DIR)/cmsg32.so
	@python3 -c 'import pathlib, subprocess; root=pathlib.Path("$(BUILD_DIR)"); results=[(abi,subprocess.run(["./lunaria",str(root / ("cmsg%d.so" % abi))],stdout=subprocess.PIPE,stderr=subprocess.STDOUT,timeout=15).stdout.decode(errors="replace")) for abi in (64,32)]; [(root / ("cmsg%d.out" % abi)).write_text(out) for abi,out in results]; [print("\n".join(x for x in out.splitlines() if "cmsg" in x and "RESULT" in x)) for abi,out in results]; assert all("RESULT PASS" in out and "RESULT FAIL" not in out for abi,out in results)'

$(eval $(call GUEST_ABI_TEST,file-stream,test/file_stream_test.c,$(ABI32_CC)))

.PHONY: file-stream-test
file-stream-test: lunaria $(BUILD_DIR)/file-stream64.so $(BUILD_DIR)/file-stream32.so
	@python3 test/run_guest_results.py $(BUILD_DIR)/file-stream64.so $(BUILD_DIR)/file-stream32.so

$(BUILD_DIR)/mmap-image64.so: test/mmap_image_test.c | $(BUILD_DIR)
	$(ABI64_CC) -o $@ $<
.PHONY: mmap-image-test
mmap-image-test: lunaria $(BUILD_DIR)/mmap-image64.so
	@rc=0; for n in 1 4; do \
	    timeout -k 2s 15s env LUNARIA_A64_ENGINES=$$n ./lunaria $(BUILD_DIR)/mmap-image64.so > $(BUILD_DIR)/mmap-image64.out 2>&1; \
	    grep 'mmap-image.*RESULT' $(BUILD_DIR)/mmap-image64.out; \
	    grep -q 'RESULT PASS' $(BUILD_DIR)/mmap-image64.out && ! grep -q 'RESULT FAIL' $(BUILD_DIR)/mmap-image64.out || rc=1; \
	done; exit $$rc

$(BUILD_DIR)/test_ui_lifecycle: test/ui_lifecycle_test.c $(LUNA_UI_DIR)/luna-ui.h | $(BUILD_DIR)
	clang -std=c11 -g -O1 -fsanitize=address -D_GNU_SOURCE -I$(LUNA_UI_DIR) $< \
	    -lm -ldl -lglfw -lGLESv2 -o $@
# luna-ui render/memory benchmark (EGL pbuffer, GLES3).  Compare against an
# older tree with:  make ui-bench LUNA_UI_DIR=/path/to/older/luna-ui
$(BUILD_DIR)/test_ui_bench: test/ui_bench.c $(LUNA_UI_DIR)/luna-ui.h | $(BUILD_DIR)
	$(CC) -std=c11 -O2 -g -D_GNU_SOURCE -w -I$(LUNA_UI_DIR) $< \
	    -lm -ldl -lEGL -lGLESv2 -o $@
.PHONY: ui-bench
ui-bench: $(BUILD_DIR)/test_ui_bench
	$(BUILD_DIR)/test_ui_bench

.PHONY: ui-lifecycle-test
ui-lifecycle-test: $(BUILD_DIR)/test_ui_lifecycle
	ASAN_OPTIONS=detect_leaks=0 $(BUILD_DIR)/test_ui_lifecycle

.PHONY: arsc-bag-test
arsc-bag-test: test/test_arsc_bag
	./test/test_arsc_bag

test/test_arsc_bag: test/arsc_bag_test.c src/arm_exec.h
	$(CC) -std=c11 -Wall -Wextra -Werror -Isrc $< -o $@

# The same scope tests cover both ELF classes and both dynamic hash formats.
.PHONY: linker-scope-test
linker-scope-test:
	$(CC) -std=c11 -Wall -Wextra -Werror -pthread test/linker_scope_test.c src/linker64.c -o /tmp/lunaria-linker-scope-test
	/tmp/lunaria-linker-scope-test

# ARM32 runs the same dlopen suite and constructor-order fixture as ARM64.
test/dl32/libdlfixture.so: test/dlopen_fixture.c
	@mkdir -p test/dl32
	clang -target armv7a-linux-gnueabi -fPIC -shared -nostdlib -O1 -fuse-ld=lld -Wl,-soname,libdlfixture.so -Wl,-init,fixture_init -o $@ $<
test/dl32/libdlmissing.so: test/dlopen_fixture.c
	@mkdir -p test/dl32
	clang -target armv7a-linux-gnueabi -fPIC -shared -nostdlib -O1 -fuse-ld=lld -DREQUIRE_MISSING -Wl,--unresolved-symbols=ignore-all -Wl,-soname,libdlmissing.so -o $@ $<
test/dl32/libdlweak.so: test/dlopen_fixture.c
	@mkdir -p test/dl32
	clang -target armv7a-linux-gnueabi -fPIC -shared -nostdlib -O1 -fuse-ld=lld -DREQUIRE_WEAK -Wl,--unresolved-symbols=ignore-all -Wl,-soname,libdlweak.so -o $@ $<
test/libdltest32.so: test/dlopen_test.c
	$(ABI32_BASE_CC) -std=c11 '-DDL_FIXTURE_DIR="$(PWD)/test/dl32"' -Wl,--unresolved-symbols=ignore-all -Wl,-soname,libdltest32.so -o $@ $<
.PHONY: dl-test32
dl-test32: lunaria test/dvm_test.dex test/libdltest32.so test/dl32/libdlunrelated.so test/dl32/libdldependent.so test/dl32/libdlfixture.so test/dl32/libdlmissing.so test/dl32/libdlweak.so
	@mkdir -p $(BUILD_DIR)/dltest-vm
	@cp test/dvm_test.dex $(BUILD_DIR)/dltest-vm/classes.dex
	@ANDROID_PACKAGE_CODE_PATH="$(BUILD_DIR)/dltest-vm" LD_LIBRARY_PATH="$(PWD):$(PWD)/runtime" ./lunaria test/libdltest32.so 2>&1 | tee /tmp/lunaria-dltest32.log | rg 'dltest|cannot locate'
	@rg -q 'RESULT PASS' /tmp/lunaria-dltest32.log

# Run the same JNI reflection metadata regression on both guest ABIs.
test/libjnireflection64.so: test/jni_reflection_test.c
	$(ABI64_CC) -std=c11 -Wl,-soname,libjnireflection64.so -o $@ $<
test/libjnireflection32.so: test/jni_reflection_test.c
	$(ABI32_BASE_CC) -std=c11 -Wl,-soname,libjnireflection32.so -o $@ $<
.PHONY: jni-reflection-test
jni-reflection-test: lunaria test/libjnireflection64.so test/libjnireflection32.so test/dvm_test.dex
	@mkdir -p $(BUILD_DIR)/jni-reflection
	@cp test/dvm_test.dex $(BUILD_DIR)/jni-reflection/classes.dex
	@LD_LIBRARY_PATH="$(PWD):$(PWD)/runtime" ANDROID_PACKAGE_CODE_PATH="$(BUILD_DIR)/jni-reflection" ./lunaria test/libjnireflection64.so > /tmp/lunaria-jnireflection64.log 2>&1 || test $$? -eq 1
	@rg 'jnireflection.*RESULT|jnireflection.*FAIL' /tmp/lunaria-jnireflection64.log
	@rg -q 'RESULT PASS' /tmp/lunaria-jnireflection64.log && ! rg -q 'RESULT FAIL' /tmp/lunaria-jnireflection64.log
	@LD_LIBRARY_PATH="$(PWD):$(PWD)/runtime" ANDROID_PACKAGE_CODE_PATH="$(BUILD_DIR)/jni-reflection" ./lunaria test/libjnireflection32.so > /tmp/lunaria-jnireflection32.log 2>&1 || test $$? -eq 1
	@rg 'jnireflection.*RESULT|jnireflection.*FAIL' /tmp/lunaria-jnireflection32.log
	@rg -q 'RESULT PASS' /tmp/lunaria-jnireflection32.log && ! rg -q 'RESULT FAIL' /tmp/lunaria-jnireflection32.log

# Build the same dependency/addend fixture for both ELF classes.
test/libdldependent.so: test/dlopen_dependency.c test/libdlfixture.so
	clang -target aarch64-linux-gnu -fPIC -shared -nostdlib -O1 -fuse-ld=lld -Wl,-soname,libdldependent.so -Ltest -o $@ $< -ldlfixture
test/dl32/libdldependent.so: test/dlopen_dependency.c test/dl32/libdlfixture.so
	clang -target armv7a-linux-gnueabi -fPIC -shared -nostdlib -O1 -fuse-ld=lld -Wl,-soname,libdldependent.so -Ltest/dl32 -o $@ $< -ldlfixture

test/libeglquery64.so: test/egl_query_context_test.c
	$(ABI64_CC) -std=c11 -Wl,-soname,libeglquery64.so -o $@ $<
test/libglesformat64.so: test/gles_format_test.c
	$(ABI64_CC) -std=c11 -Wl,-soname,libglesformat64.so -o $@ $<
test/libeglquery32.so: test/egl_query_context_test.c
	$(ABI32_BASE_CC) -std=c11 -Wl,-soname,libeglquery32.so -o $@ $<
.PHONY: egl-query-test
egl-query-test: lunaria test/libeglquery64.so test/libeglquery32.so $(BUILD_DIR)/egl-thread/code/classes.dex
	@ANDROID_PACKAGE_CODE_PATH="$(BUILD_DIR)/egl-thread/code" LD_LIBRARY_PATH="$(PWD):$(PWD)/runtime" ./lunaria test/libeglquery64.so 2>&1 | tee /tmp/lunaria-eglquery64.log | rg 'eglquery|cannot locate'
	@rg -q 'RESULT PASS' /tmp/lunaria-eglquery64.log && ! rg -q 'RESULT FAIL' /tmp/lunaria-eglquery64.log
	@ANDROID_PACKAGE_CODE_PATH="$(BUILD_DIR)/egl-thread/code" LD_LIBRARY_PATH="$(PWD):$(PWD)/runtime" ./lunaria test/libeglquery32.so 2>&1 | tee /tmp/lunaria-eglquery32.log | rg 'eglquery|cannot locate'
	@rg -q 'RESULT PASS' /tmp/lunaria-eglquery32.log && ! rg -q 'RESULT FAIL' /tmp/lunaria-eglquery32.log

$(BUILD_DIR)/egl-thread/code/classes.dex: test/make_egl_thread_dex.py test/make_dex.py
	python3 test/make_egl_thread_dex.py $@
$(BUILD_DIR)/egl-thread32.so: test/egl_thread_test.c | $(BUILD_DIR)
	$(ABI32_CC) -std=c11 -o $@ $<
.PHONY: egl-thread-test
$(BUILD_DIR)/egl-owner64/libmain.so: test/egl_ownership_test.c | $(BUILD_DIR)
	@mkdir -p $(dir $@)
	$(ABI64_CC) -std=c11 -o $@ $<
$(BUILD_DIR)/egl-owner32/libmain.so: test/egl_ownership_test.c | $(BUILD_DIR)
	@mkdir -p $(dir $@)
	$(ABI32_CC) -std=c11 -o $@ $<
.PHONY: egl-ownership-test
egl-ownership-test: lunaria $(BUILD_DIR)/egl-owner64/libmain.so $(BUILD_DIR)/egl-owner32/libmain.so $(BUILD_DIR)/native-activity/classes.dex
	ANDROID_PACKAGE_CODE_PATH="$(BUILD_DIR)/native-activity" ANDROID_LAUNCH_ACTIVITY=test.NativeActivityFixture \
	    LUNARIA_MAX_FRAMES=600 python3 test/run_guest_results.py $(BUILD_DIR)/egl-owner64/libmain.so $(BUILD_DIR)/egl-owner32/libmain.so

egl-thread-test: lunaria $(BUILD_DIR)/egl-thread/code/classes.dex $(BUILD_DIR)/egl-thread32.so
	@ANDROID_PACKAGE_CODE_PATH="$(BUILD_DIR)/egl-thread/code" python3 test/run_guest_results.py $(BUILD_DIR)/egl-thread32.so

test/libdlunrelated.so: test/dlopen_unrelated.c
	clang -target aarch64-linux-gnu -fPIC -shared -nostdlib -O1 -fuse-ld=lld -Wl,-soname,libdlunrelated.so -o $@ $<
test/dl32/libdlunrelated.so: test/dlopen_unrelated.c
	@mkdir -p test/dl32
	clang -target armv7a-linux-gnueabi -fPIC -shared -nostdlib -O1 -fuse-ld=lld -Wl,-soname,libdlunrelated.so -o $@ $<

# Raw ZIP streams must expose their reset state to both Android ABIs.
$(eval $(call GUEST_ABI_TEST,zlib-stream,test/zlib_stream_test.c,$(ABI32_CC),-std=c11))

.PHONY: zlib-stream-test
zlib-stream-test: lunaria $(BUILD_DIR)/zlib-stream32.so $(BUILD_DIR)/zlib-stream64.so
	@set -e; for abi in 32 64; do \
	  LUNARIA_AUDIO=0 LUNARIA_MAX_FRAMES=1 ./lunaria $(BUILD_DIR)/zlib-stream$$abi.so > $(BUILD_DIR)/zlib-stream$$abi.log 2>&1 || true; \
	  grep 'zstream.*\(FAIL\|RESULT\)' $(BUILD_DIR)/zlib-stream$$abi.log; \
	  grep -q 'RESULT PASS' $(BUILD_DIR)/zlib-stream$$abi.log; \
	done

$(eval $(call GUEST_ABI_TEST,cond-callback-reuse,test/cond_callback_reuse_test.c,$(ABI32_CC),-std=c11))

.PHONY: cond-callback-reuse-test
cond-callback-reuse-test: lunaria $(BUILD_DIR)/cond-callback-reuse32.so $(BUILD_DIR)/cond-callback-reuse64.so
	@set -e; for abi in 32 64; do \
	  timeout -k 2s 20s env LUNARIA_AUDIO=0 LUNARIA_MAX_FRAMES=1 ./lunaria $(BUILD_DIR)/cond-callback-reuse$$abi.so > $(BUILD_DIR)/cond-callback-reuse$$abi.log 2>&1 || true; \
	  grep 'cond-callback-reuse.*\(FAIL\|RESULT\)' $(BUILD_DIR)/cond-callback-reuse$$abi.log; \
	  grep -q 'RESULT PASS' $(BUILD_DIR)/cond-callback-reuse$$abi.log; \
	done

.PHONY: resource-index-test
resource-index-test:
	python3 test/resource_index_test.py

.PHONY: disk-read-pool-test
disk-read-pool-test:
	python3 test/disk_read_pool_test.py

.PHONY: pthread-once-publication-test
.PHONY: cxa-guard-publication-test
$(eval $(call GUEST_ABI_TEST,guard_publication,test/cxa_guard_publication_test.c,$(ABI32_HF_CC),-std=c11))
$(BUILD_DIR)/guard_svc_addresses: test/cxa_guard_svc_addresses.cpp src/arm_exec.h src/arm.h src/svc_ids.h src/lunaria_os.h $(LUNA_OS_OBJ) | $(BUILD_DIR)
	$(CXX) -std=c++20 -Isrc $< $(LUNA_OS_OBJ) \
	    $(HOST_WINDOW_LIBS) $(HOST_AUDIO_LIBS) $(HOST_SYSTEM_DL_LIBS) \
	    $(HOST_CHARSET_LIBS) $(HOST_OS_TEST_LIBS) -lpthread -o $@

$(BUILD_DIR)/guard_svc_addresses.h: $(BUILD_DIR)/guard_svc_addresses
	$< > $@

$(eval $(call GUEST_ABI_TEST,guard_svc_publication,test/cxa_guard_publication_test.c $(BUILD_DIR)/guard_svc_addresses.h,$(ABI32_HF_CC),-I$(BUILD_DIR) -DLUNA_GUARD_SVC -std=c11))
cxa-guard-publication-test: lunaria $(BUILD_DIR)/guard_publication64.so $(BUILD_DIR)/guard_publication32.so $(BUILD_DIR)/guard_svc_publication64.so $(BUILD_DIR)/guard_svc_publication32.so
	@set -e; for mode in guard_publication guard_svc_publication; do for abi in 64 32; do \
	    timeout -k 2s 15s env LUNARIA_AUDIO=0 ./lunaria $(BUILD_DIR)/$$mode$$abi.so \
	        > $(BUILD_DIR)/$$mode$$abi.log 2>&1 || test "$$?" -eq 1; \
	    grep 'guardpublication.*RESULT' $(BUILD_DIR)/$$mode$$abi.log; \
	    grep -q 'guardpublication.*RESULT PASS' $(BUILD_DIR)/$$mode$$abi.log; \
	done; done

$(eval $(call GUEST_ABI_TEST,once_publication,test/pthread_once_publication_test.c,$(ABI32_HF_CC),-std=c11))
.PHONY: kuser-helpers-test
$(BUILD_DIR)/kuser_helpers32.so: test/kuser_helpers_test.c | $(BUILD_DIR)
	$(ABI32_HF_CC) -std=c11 -o $@ $<

$(BUILD_DIR)/kuser_helpers_thumb32.so: test/kuser_helpers_test.c | $(BUILD_DIR)
	clang -target armv7a-linux-gnueabihf -mfloat-abi=softfp -mthumb $(ABI_TEST_CFLAGS) -std=c11 -o $@ $<

kuser-helpers-test: lunaria $(BUILD_DIR)/kuser_helpers32.so $(BUILD_DIR)/kuser_helpers_thumb32.so
	@set -e; for mode in 32 _thumb32; do \
	    timeout -k 2s 30s env LUNARIA_AUDIO=0 ./lunaria $(BUILD_DIR)/kuser_helpers$$mode.so \
	        > $(BUILD_DIR)/kuser_helpers$$mode.log 2>&1 || test "$$?" -eq 1; \
	    grep 'kuser.*RESULT' $(BUILD_DIR)/kuser_helpers$$mode.log; \
	    grep -q 'kuser.*RESULT PASS' $(BUILD_DIR)/kuser_helpers$$mode.log; \
	done

pthread-once-publication-test: lunaria $(BUILD_DIR)/once_publication64.so $(BUILD_DIR)/once_publication32.so
	@set -e; for abi in 64 32; do \
	    timeout -k 2s 15s env LUNARIA_AUDIO=0 ./lunaria $(BUILD_DIR)/once_publication$$abi.so \
	        > $(BUILD_DIR)/once_publication$$abi.log 2>&1 || test "$$?" -eq 1; \
	    grep 'oncepublication.*RESULT' $(BUILD_DIR)/once_publication$$abi.log; \
	    grep -q 'oncepublication.*RESULT PASS' $(BUILD_DIR)/once_publication$$abi.log; \
	done

.PHONY: thread-join-publication-test
$(eval $(call GUEST_ABI_TEST,join_publication,test/thread_join_publication_test.c,$(ABI32_HF_CC),-std=c11))
thread-join-publication-test: lunaria $(BUILD_DIR)/join_publication64.so $(BUILD_DIR)/join_publication32.so
	@set -e; for abi in 64 32; do \
	    timeout -k 2s 15s env LUNARIA_AUDIO=0 ./lunaria $(BUILD_DIR)/join_publication$$abi.so \
	        > $(BUILD_DIR)/join_publication$$abi.log 2>&1 || test "$$?" -eq 1; \
	    grep 'joinpublication.*RESULT' $(BUILD_DIR)/join_publication$$abi.log; \
	    grep -q 'joinpublication.*RESULT PASS' $(BUILD_DIR)/join_publication$$abi.log; \
	done

.PHONY: thread-tls-test
$(BUILD_DIR)/thread_tls_test.so: test/thread_tls_test.c | $(BUILD_DIR)
	$(ABI64_CC) -std=c11 -o $@ $<

$(BUILD_DIR)/thread_tls_test32.so: test/thread_tls_test.c | $(BUILD_DIR)
	$(ABI32_HF_CC) -std=c11 -o $@ $<

thread-tls-test: lunaria $(BUILD_DIR)/thread_tls_test.so $(BUILD_DIR)/thread_tls_test32.so
	@timeout -k 2s 30s env LUNARIA_A64_ENGINES=4 LUNARIA_AUDIO=0 \
	    ./lunaria $(BUILD_DIR)/thread_tls_test.so > $(BUILD_DIR)/thread_tls_test.log 2>&1 || true
	@grep 'threadtls.*RESULT' $(BUILD_DIR)/thread_tls_test.log
	@grep -q 'threadtls.*RESULT PASS' $(BUILD_DIR)/thread_tls_test.log && \
	    ! grep -q 'no caller stack.*skipped' $(BUILD_DIR)/thread_tls_test.log
	@timeout -k 2s 30s env LUNARIA_AUDIO=0 \
	    ./lunaria $(BUILD_DIR)/thread_tls_test32.so > $(BUILD_DIR)/thread_tls_test32.log 2>&1 || true
	@grep 'threadtls.*RESULT' $(BUILD_DIR)/thread_tls_test32.log
	@grep -q 'threadtls.*RESULT PASS' $(BUILD_DIR)/thread_tls_test32.log && \
	    ! grep -q 'no caller stack.*skipped' $(BUILD_DIR)/thread_tls_test32.log

# What the applications of issue 75 needed: ELF TLS of any size in a dlopen()ed
# library, fstatat() relative to a directory, asynchronous MediaCodec, the UE5
# metadata names, and program headers whose e_phentsize a packer has scrambled.
.PHONY: app-load-test
$(BUILD_DIR)/dynamic_tls64.so: test/dynamic_tls_test.c | $(BUILD_DIR)
	$(ABI64_CC) -std=gnu11 -o $@ $<
# Linked at an address beyond any image range: Android maps it like any other.
$(BUILD_DIR)/high_base64.so: test/dynamic_tls_test.c | $(BUILD_DIR)
	$(ABI64_CC) -std=gnu11 -Wl,--image-base=0x280000000 -o $@ $<
$(eval $(call GUEST_ABI_TEST,dirfd_stat,test/dirfd_stat_test.c,$(ABI32_CC),-std=gnu11))
$(eval $(call GUEST_ABI_TEST,ndk_media_async,test/ndk_media_async_test.c src/luna_media_codec.h,$(ABI32_CC),-std=gnu11))
$(eval $(call GUEST_ABI_TEST,ue_display_metrics,test/ue_display_metrics_test.c,$(ABI32_CC),-std=gnu11))
$(BUILD_DIR)/phentsize64.so: $(BUILD_DIR)/ue_display_metrics64.so
	cp $< $@ && printf '\377\377' | dd of=$@ bs=1 seek=54 conv=notrunc status=none
APP_LOAD_TESTS = $(addprefix $(BUILD_DIR)/,dynamic_tls64.so high_base64.so phentsize64.so \
	$(foreach t,dirfd_stat ndk_media_async ue_display_metrics,$(t)64.so $(t)32.so))
app-load-test: lunaria $(APP_LOAD_TESTS)
	LUNARIA_PACKAGES=none LUNARIA_AUDIO=0 python3 test/run_guest_results.py $(APP_LOAD_TESTS)

.PHONY: yield-hint-test
$(BUILD_DIR)/test_yield_hint: test/yield_hint_test.cpp $(DYNARMIC_LIB) | $(BUILD_DIR)
	$(CXX) -std=c++20 -O2 -g $(DYNARMIC_INCS) $< \
	    $(DYNARMIC_LIBS) -lpthread -o $@
yield-hint-test: $(BUILD_DIR)/test_yield_hint
	$(BUILD_DIR)/test_yield_hint

.PHONY: yield-hint-guest-test
$(BUILD_DIR)/yield_hint_guest.so: test/yield_hint_guest.c | $(BUILD_DIR)
	$(ABI64_CC) -O2 -std=c11 -o $@ $<
yield-hint-guest-test: lunaria $(BUILD_DIR)/yield_hint_guest.so
	@timeout -k 2s 30s env LUNARIA_AUDIO=0 \
	    ./lunaria $(BUILD_DIR)/yield_hint_guest.so > $(BUILD_DIR)/yield_hint_guest.log 2>&1 || true
	@grep 'yield-bench' $(BUILD_DIR)/yield_hint_guest.log
	@grep -q 'yield-bench.*RESULT PASS' $(BUILD_DIR)/yield_hint_guest.log

.PHONY: resource-packages-test
resource-packages-test:
	python3 test/resource_packages_test.py

# Host C parser: text, Unicode entities and Android Html span ranges.
test/test_html: test/html_test.c src/luna-ui/luna-ui.h
	$(CC) -std=c11 -g -O1 -Wall -Wextra $(SANITIZE) -Isrc test/html_test.c -o $@ -lm
html-test: test/test_html
	./test/test_html
.PHONY: html-test

test/test_dvm: test/spannable_append_tests.h test/parcel_string_tests.h

$(BUILD_DIR)/test_posix_timer: test/posix_timer_core_test.c src/lunaria_os.h | $(BUILD_DIR)
	$(CC) -std=c11 -D_GNU_SOURCE -g -O1 -Wall -Wextra -Wpedantic $(DVM_TEST_SAN) -Isrc test/posix_timer_core_test.c -o $@
.PHONY: posix-timer-core-test
posix-timer-core-test: $(BUILD_DIR)/test_posix_timer
	$(BUILD_DIR)/test_posix_timer

$(eval $(call GUEST_ABI_TEST,posix_timer,test/posix_timer_guest_test.c,$(ABI32_CC),-std=c11))

.PHONY: posix-timer-test
posix-timer-test: lunaria $(BUILD_DIR)/posix_timer64.so $(BUILD_DIR)/posix_timer32.so
	LUNARIA_AUDIO=0 python3 test/run_guest_results.py $(BUILD_DIR)/posix_timer64.so $(BUILD_DIR)/posix_timer32.so

$(eval $(call GUEST_ABI_TEST,syscall-file,test/syscall_file_test.c,$(ABI32_CC)))

.PHONY: syscall-file-test
syscall-file-test: lunaria $(BUILD_DIR)/syscall-file64.so $(BUILD_DIR)/syscall-file32.so
	@python3 test/run_guest_results.py $(BUILD_DIR)/syscall-file64.so $(BUILD_DIR)/syscall-file32.so

$(eval $(call GUEST_ABI_TEST,capget,test/capget_test.c,$(ABI32_CC),-std=c11))

.PHONY: capget-test
capget-test: lunaria $(BUILD_DIR)/capget64.so $(BUILD_DIR)/capget32.so
	@python3 test/run_guest_results.py $(BUILD_DIR)/capget64.so $(BUILD_DIR)/capget32.so

$(eval $(call GUEST_ABI_TEST,aaudio-thread,test/aaudio_thread_test.c,$(ABI32_CC),-std=c11))

.PHONY: aaudio-thread-test
aaudio-thread-test: lunaria $(BUILD_DIR)/aaudio-thread64.so $(BUILD_DIR)/aaudio-thread32.so
	@python3 test/run_guest_results.py $(BUILD_DIR)/aaudio-thread64.so $(BUILD_DIR)/aaudio-thread32.so

$(eval $(call GUEST_ABI_TEST,callback-mutex-wait,test/callback_mutex_wait_test.c,$(ABI32_CC),-std=c11))

.PHONY: callback-mutex-wait-test
callback-mutex-wait-test: lunaria $(BUILD_DIR)/callback-mutex-wait64.so $(BUILD_DIR)/callback-mutex-wait32.so
	@LUNARIA_CB_SECONDS=0.002 python3 test/run_guest_results.py $(BUILD_DIR)/callback-mutex-wait64.so $(BUILD_DIR)/callback-mutex-wait32.so

$(eval $(call GUEST_ABI_TEST,callback-wait-idle,test/callback_wait_idle_test.c,$(ABI32_CC),-std=c11))

# One engine more than there are waiters, so that each blocks an engine of its own.
.PHONY: callback-wait-idle-test
callback-wait-idle-test: lunaria $(BUILD_DIR)/callback-wait-idle64.so
	@LUNARIA_A64_ENGINES=4 LUNARIA_TEST_CPU_SECONDS=1.5 python3 test/run_guest_results.py $(BUILD_DIR)/callback-wait-idle64.so

$(eval $(call GUEST_ABI_TEST,callback-yield,test/callback_yield_test.c,$(ABI32_CC),-std=c11))

.PHONY: callback-yield-test
callback-yield-test: lunaria $(BUILD_DIR)/callback-yield64.so $(BUILD_DIR)/callback-yield32.so
	@python3 test/run_guest_results.py $(BUILD_DIR)/callback-yield64.so $(BUILD_DIR)/callback-yield32.so

$(BUILD_DIR)/jni-many-args/code/classes.dex: test/make_jni_many_args_dex.py test/make_dex.py
	python3 test/make_jni_many_args_dex.py $@

$(BUILD_DIR)/jni-array-owner/code/classes.dex: test/make_jni_array_owner_dex.py test/make_dex.py
	python3 test/make_jni_array_owner_dex.py $@

$(eval $(call GUEST_ABI_TEST,jni-array-owner,test/jni_array_owner_test.c,$(ABI32_CC),-std=c11))

.PHONY: jni-array-owner-test
jni-array-owner-test: lunaria $(BUILD_DIR)/jni-array-owner/code/classes.dex $(BUILD_DIR)/jni-array-owner64.so $(BUILD_DIR)/jni-array-owner32.so
	@ANDROID_PACKAGE_CODE_PATH="$(BUILD_DIR)/jni-array-owner/code" python3 test/run_guest_results.py $(BUILD_DIR)/jni-array-owner64.so $(BUILD_DIR)/jni-array-owner32.so

$(eval $(call GUEST_ABI_TEST,jni-payload-lifetime,test/jni_payload_lifetime_test.c,$(ABI32_CC),-std=c11))

.PHONY: jni-payload-lifetime-test
jni-payload-lifetime-test: lunaria $(BUILD_DIR)/jni-array-owner/code/classes.dex $(BUILD_DIR)/jni-payload-lifetime64.so $(BUILD_DIR)/jni-payload-lifetime32.so
	@ANDROID_PACKAGE_CODE_PATH="$(BUILD_DIR)/jni-array-owner/code" python3 test/run_guest_results.py $(BUILD_DIR)/jni-payload-lifetime64.so $(BUILD_DIR)/jni-payload-lifetime32.so

# JNI-created Java objects must be reclaimable once native and Java roots die.
$(eval $(call GUEST_ABI_TEST,jni-managed-lifetime,test/jni_managed_lifetime_test.c,$(ABI32_CC),-std=c11))

.PHONY: jni-managed-lifetime-test
jni-managed-lifetime-test: lunaria $(BUILD_DIR)/jni-array-owner/code/classes.dex $(BUILD_DIR)/jni-managed-lifetime64.so $(BUILD_DIR)/jni-managed-lifetime32.so
	@ANDROID_PACKAGE_CODE_PATH="$(BUILD_DIR)/jni-array-owner/code" python3 test/run_guest_results.py $(BUILD_DIR)/jni-managed-lifetime64.so $(BUILD_DIR)/jni-managed-lifetime32.so

$(eval $(call GUEST_ABI_TEST,jni-many-args,test/jni_many_args_test.c,$(ABI32_CC),-std=c11))

.PHONY: jni-many-args-test
jni-many-args-test: lunaria $(BUILD_DIR)/jni-many-args/code/classes.dex $(BUILD_DIR)/jni-many-args64.so $(BUILD_DIR)/jni-many-args32.so
	@ANDROID_PACKAGE_CODE_PATH="$(BUILD_DIR)/jni-many-args/code" python3 test/run_guest_results.py $(BUILD_DIR)/jni-many-args64.so $(BUILD_DIR)/jni-many-args32.so

$(BUILD_DIR)/jni-lifecycle/code/classes.dex: test/make_jni_lifecycle_dex.py test/make_dex.py
	python3 test/make_jni_lifecycle_dex.py $(BUILD_DIR)/jni-lifecycle/code

$(eval $(call GUEST_ABI_TEST,jni-lifecycle,test/jni_lifecycle_transaction_test.c,$(ABI32_CC),-std=c11))

.PHONY: jni-lifecycle-transaction-test
jni-lifecycle-transaction-test: lunaria $(BUILD_DIR)/jni-lifecycle/code/classes.dex $(BUILD_DIR)/jni-lifecycle64.so $(BUILD_DIR)/jni-lifecycle32.so
	@ANDROID_PACKAGE_CODE_PATH="$(BUILD_DIR)/jni-lifecycle/code" ANDROID_PACKAGE_NAME=test.lifecycle ANDROID_LAUNCH_ACTIVITY=test.LifecycleParent ANDROID_ACTIVITIES="$$(cat $(BUILD_DIR)/jni-lifecycle/code/activities.txt)" python3 test/run_guest_results.py $(BUILD_DIR)/jni-lifecycle64.so $(BUILD_DIR)/jni-lifecycle32.so

# Real A64 instruction fetch must reach the Vulkan host-call dispatcher.
$(BUILD_DIR)/vulkan-guest64.so: test/vulkan_guest_test.c | $(BUILD_DIR)
	$(ABI64_CC) -std=c11 -o $@ $<
.PHONY: vulkan-guest-test
vulkan-guest-test: lunaria $(BUILD_DIR)/vulkan-guest64.so
	@python3 test/run_guest_results.py $(BUILD_DIR)/vulkan-guest64.so

$(eval $(call GUEST_ABI_TEST,mmap-abi,test/mmap64_test.c,$(ABI32_ANDROID_CC),-std=c11,$(ABI64_ANDROID_CC)))

.PHONY: mmap-abi-test
mmap-abi-test: lunaria $(BUILD_DIR)/mmap-abi64.so $(BUILD_DIR)/mmap-abi32.so
	@python3 test/run_guest_results.py $(BUILD_DIR)/mmap-abi64.so $(BUILD_DIR)/mmap-abi32.so

$(BUILD_DIR)/settings-identity/code/classes.dex: test/make_settings_identity_dex.py test/make_dex.py
	python3 test/make_settings_identity_dex.py $@
$(eval $(call GUEST_ABI_TEST,settings-identity,test/settings_identity_test.c,$(ABI32_BASE_CC)))

.PHONY: settings-identity-test
settings-identity-test: lunaria $(BUILD_DIR)/settings-identity/code/classes.dex $(BUILD_DIR)/settings-identity32.so $(BUILD_DIR)/settings-identity64.so
	@ANDROID_PACKAGE_CODE_PATH="$(abspath $(BUILD_DIR))/settings-identity/code" ANDROID_PACKAGE_NAME=test.settings python3 test/run_guest_results.py $(BUILD_DIR)/settings-identity32.so $(BUILD_DIR)/settings-identity64.so

$(eval $(call GUEST_ABI_TEST,classloader,test/classloader_lifetime_test.c,$(ABI32_BASE_CC)))

.PHONY: classloader-lifetime-test
classloader-lifetime-test: lunaria $(BUILD_DIR)/classloader32.so $(BUILD_DIR)/classloader64.so
	@python3 test/run_guest_results.py $(BUILD_DIR)/classloader32.so $(BUILD_DIR)/classloader64.so

# /proc is the emulator's, never the host's (POLICY block above synthetic_proc_path
# in src/arm_exec.cpp): stat/access/readlink/chdir on it answer for the modeled
# Android process, through bionic and through the raw syscall.
$(eval $(call GUEST_ABI_TEST,proc_ns,test/proc_namespace_test.c,$(ABI32_BASE_CC)))

.PHONY: proc-namespace-test
proc-namespace-test: lunaria $(BUILD_DIR)/proc_ns32.so $(BUILD_DIR)/proc_ns64.so
	@python3 test/run_guest_results.py $(BUILD_DIR)/proc_ns32.so $(BUILD_DIR)/proc_ns64.so

# A freed small block is parked (scudo-like quarantine) before it is reused.
$(eval $(call GUEST_ABI_TEST,heap_q,test/heap_quarantine_test.c,$(ABI32_BASE_CC)))

.PHONY: heap-quarantine-test
heap-quarantine-test: lunaria $(BUILD_DIR)/heap_q32.so $(BUILD_DIR)/heap_q64.so
	@python3 test/run_guest_results.py $(BUILD_DIR)/heap_q32.so $(BUILD_DIR)/heap_q64.so

# kill uses a process ID and errno, unlike pthread_kill's handle/error number.
KILL_PROCESS_FIXTURES = $(foreach abi,32 64,$(foreach route,0 1 2,$(BUILD_DIR)/kill_process$(abi)_$(route).so))
$(BUILD_DIR)/kill_process32_%.so: test/kill_process_test.c | $(BUILD_DIR)
	$(ABI32_CC) -std=c11 -DKILL_ROUTE=$* -o $@ $<
$(BUILD_DIR)/kill_process64_%.so: test/kill_process_test.c | $(BUILD_DIR)
	$(ABI64_CC) -std=c11 -DKILL_ROUTE=$* -o $@ $<
.PHONY: kill-process-test
$(eval $(call GUEST_ABI_TEST,kill_process_worker,test/kill_process_test.c,$(ABI32_CC),-std=c11 -DKILL_FROM_WORKER))

$(BUILD_DIR)/kill_process_sigterm64.so: test/kill_process_test.c | $(BUILD_DIR)
	$(ABI64_CC) -std=c11 -DKILL_WITH_SIGTERM -o $@ $<

KILL_PROCESS_FIXTURES += $(BUILD_DIR)/kill_process_worker32.so $(BUILD_DIR)/kill_process_worker64.so $(BUILD_DIR)/kill_process_sigterm64.so
kill-process-test: lunaria $(KILL_PROCESS_FIXTURES)
	@python3 test/run_kill_process_test.py $(KILL_PROCESS_FIXTURES)

$(BUILD_DIR)/apk_service_manifest_probe: test/apk_service_manifest_probe.c src/apk.c src/lunaria_file.h src/dvm/charset.c src/lunaria_file.c | $(BUILD_DIR)
	$(CC) -std=c11 -D_GNU_SOURCE -O1 -ffunction-sections -fdata-sections $(CPPFLAGS) -Isrc test/apk_service_manifest_probe.c src/dvm/charset.c src/lunaria_file.c $(UNITY_TEST_GC) -lz -lpthread -lm -o $@
.PHONY: apk-service-manifest-test
apk-service-manifest-test: $(BUILD_DIR)/apk_service_manifest_probe
	python3 test/apk_service_manifest_test.py $<

.PHONY: service-context-test
service-context-test: test/test_dvm
	./test/test_dvm --service-context-test

.PHONY: inflater-prefix-test
inflater-prefix-test: test/test_dvm
	./test/test_dvm --inflater-prefix-test

$(BUILD_DIR)/process_ipc_test: test/process_ipc_test.c src/luna_process_ipc.c src/lunaria_os.h | $(BUILD_DIR)
	$(CC) -std=c11 -g -O1 -Wall -Wextra $(DVM_TEST_SAN) -Isrc test/process_ipc_test.c src/luna_process_ipc.c -lpthread -o $@
.PHONY: process-ipc-test
process-ipc-test: $(BUILD_DIR)/process_ipc_test
	$(BUILD_DIR)/process_ipc_test

# Linux integration: real component processes and GLFW/EGL windows on Xvfb.
.PHONY: remote-activity-test
remote-activity-test: lunaria
	xvfb-run -a python3 test/remote_activity_test.py ./lunaria
	xvfb-run -a python3 test/remote_activity_test.py ./lunaria --exit-caller

$(BUILD_DIR)/provider_plan_test: test/provider_plan_test.c src/jvm/jvm.h src/jvm/packages.c | $(BUILD_DIR)
	$(CC) -std=c11 -D_GNU_SOURCE -g -O1 -Wall -Wextra $(DVM_TEST_SAN) -ffunction-sections -fdata-sections -Isrc $< src/jvm/packages.c -Wl,--gc-sections -o $@
.PHONY: provider-plan-test
provider-plan-test: $(BUILD_DIR)/provider_plan_test
	$<

$(BUILD_DIR)/application_bootstrap_test: test/application_bootstrap_test.c src/jvm/jvm.h src/jvm/jvm.c src/linker/linker_debug.h | $(BUILD_DIR)
	$(CC) -std=c11 -D_GNU_SOURCE -g -O1 -Wall -Wextra $(DVM_TEST_SAN) -ffunction-sections -fdata-sections -Isrc $< src/jvm/jvm.c -Wl,--gc-sections -o $@
.PHONY: application-bootstrap-test
application-bootstrap-test: $(BUILD_DIR)/application_bootstrap_test
	$<

.PHONY: provider-lifecycle-test
provider-lifecycle-test: test/test_dvm
	./test/test_dvm --provider-lifecycle-test

.PHONY: service-wire-test
service-wire-test: test/test_dvm
	./test/test_dvm --service-wire-test

# Issue API regressions: real guest callbacks and guest cwd on both ARM ABIs.

$(eval $(call GUEST_ABI_TEST,issue-compat,test/issue_compat_test.c,$(ABI32_HF_CC),-Isrc))

.PHONY: issue-compat-test
issue-compat-test: lunaria $(BUILD_DIR)/issue-compat64.so $(BUILD_DIR)/issue-compat32.so
	@for abi in 64 32; do \
	    log="$(BUILD_DIR)/issue-compat$$abi.log"; \
	    root="$(BUILD_DIR)/issue-compat-root-$$abi"; \
	    mkdir -p "$$root/app/files" "$$root/external" "$$root/data" "$$root/code" "$$root/storage"; \
	    env LUNARIA_GUEST_ROOT="$$root" ANDROID_PACKAGE_NAME=com.lunaria.issuecompat \
	      ANDROID_PACKAGE_CODE_PATH="$$root/code" \
	      ANDROID_EXTERNAL_STORAGE_DIR="$$root/storage" \
	      ANDROID_FILES_DIR="$$root/app/files" ANDROID_EXTERNAL_FILES_DIR="$$root/external" \
	      ./lunaria "$(BUILD_DIR)/issue-compat$$abi.so" > "$$log" 2>&1; \
	    grep 'issuecompat' "$$log"; \
	    grep -q 'RESULT PASS' "$$log" && ! grep -q 'RESULT FAIL' "$$log" || exit 1; \
	done

.PHONY: application-binding-test
.PHONY: boot-receiver-process-test
.PHONY: intent-filter-constructor-test
test/test_dvm: test/broadcast_wire_tests.h test/manifest_broadcast_tests.h test/list_search_tests.h
.PHONY: broadcast-wire-test
.PHONY: framework-resolution-test
framework-resolution-test: test/test_dvm
	./test/test_dvm --framework-resolution-test

broadcast-wire-test: test/test_dvm
	./test/test_dvm --broadcast-wire-test

intent-filter-constructor-test: test/test_dvm
	./test/test_dvm --intent-filter-constructor-test

boot-receiver-process-test: test/test_dvm
	./test/test_dvm --boot-receiver-process-test

application-binding-test: test/test_dvm
	./test/test_dvm --application-binding-test

test/test_dvm: test/class_loader_tests.h
.PHONY: class-loader-test
class-loader-test: test/test_dvm test/dvm_test.dex
	./test/test_dvm --class-loader-test test/dvm_test.dex

.PHONY: field-cache-test
field-cache-test: test/test_dvm
	./test/test_dvm --field-cache-test

ifeq ($(LUNA_OS_NAME),Darwin)
ifneq ($(MACOS_CROSS),1)
$(MAC_DEPS)/lib/libharfbuzz.0.dylib: scripts/fetch-macos-deps.sh
	sh scripts/fetch-macos-deps.sh
endif
$(BUILD_DIR)/luna_overlay.o: $(MAC_DEPS)/lib/libharfbuzz.0.dylib
endif

test/test_dvm: test/provider_crud_tests.h

test/test_dvm: test/query_builder_tests.h

test/test_dvm: test/ec_tests.h
.PHONY: ec-test
ec-test: test/test_dvm
	./test/test_dvm --ec-test

test/test_dvm: test/storage_tests.h
.PHONY: storage-test
storage-test: test/test_dvm
	./test/test_dvm --storage-test

.PHONY: pbe-test
test/test_dvm: test/pbe_tests.h test/pbe_vectors.h
pbe-test: test/test_dvm
	./test/test_dvm --pbe-test

$(eval $(call GUEST_ABI_TEST,aaudio-contract,test/aaudio_contract_test.c,$(ABI32_CC),-std=c11))

$(BUILD_DIR)/test_aaudio_stream: test/aaudio_stream_core_test.cpp src/aaudio_stream.h | $(BUILD_DIR)
	$(CXX) -std=c++17 -O1 -g -fsanitize=address,undefined -Wall -Wextra -Isrc $< -o $@
$(BUILD_DIR)/arm_exec.o: src/aaudio_stream.h
.PHONY: sensor-queue-test rcpc-fp16-test
$(eval $(call GUEST_ABI_TEST,sensor-queue,test/sensor_queue_test.c,$(ABI32_CC),-std=c11))
sensor-queue-test: lunaria $(BUILD_DIR)/sensor-queue64.so $(BUILD_DIR)/sensor-queue32.so
	@python3 test/run_guest_results.py $(BUILD_DIR)/sensor-queue64.so $(BUILD_DIR)/sensor-queue32.so

$(BUILD_DIR)/rcpc-fp16.so: test/rcpc_fp16_test.c | $(BUILD_DIR)
	$(ABI64_CC) -march=armv8.3-a+fp16 -std=c11 -o $@ $<
rcpc-fp16-test: lunaria $(BUILD_DIR)/rcpc-fp16.so
	@python3 test/run_guest_results.py $(BUILD_DIR)/rcpc-fp16.so

.PHONY: fp-register-view-test
$(BUILD_DIR)/fp-register-view.so: test/fp_register_view_test.c | $(BUILD_DIR)
	$(ABI64_CC) -std=c11 -o $@ $<
fp-register-view-test: lunaria $(BUILD_DIR)/fp-register-view.so
	@python3 test/run_guest_results.py $(BUILD_DIR)/fp-register-view.so

.PHONY: aaudio-contract-test aaudio-core-test
aaudio-core-test: $(BUILD_DIR)/test_aaudio_stream
	$(BUILD_DIR)/test_aaudio_stream
aaudio-contract-test: lunaria $(BUILD_DIR)/aaudio-contract64.so $(BUILD_DIR)/aaudio-contract32.so
	@python3 test/run_guest_results.py $(BUILD_DIR)/aaudio-contract64.so $(BUILD_DIR)/aaudio-contract32.so

.PHONY: system-properties-test
test/test_dvm: test/system_properties_tests.h
system-properties-test: test/test_dvm
	./test/test_dvm --system-properties-test

# The device's package database: stock image packages, the running app as row 0.
.PHONY: package-inventory-test
package-inventory-test:
	$(CC) -std=c11 -D_GNU_SOURCE -ffunction-sections -fdata-sections -Isrc $(CPPFLAGS) `if test "$$(uname -s)" = Darwin; then echo -Wl,-dead_strip; else echo -Wl,--gc-sections; fi` test/package_inventory_test.c -o $(BUILD_DIR)/package-inventory-test
	rm -rf $(BUILD_DIR)/package-inventory-root
	$(BUILD_DIR)/package-inventory-test $(BUILD_DIR)/package-inventory-root

.PHONY: activity-resolution-test
test/test_dvm: test/activity_resolution_tests.h test/package_session_fixture.h
$(BUILD_DIR)/activity-launch.dex: test/make_activity_launch_dex.py test/make_dex.py | $(BUILD_DIR)
	python3 test/make_activity_launch_dex.py $@
activity-resolution-test: test/test_dvm $(BUILD_DIR)/activity-launch.dex
	./test/test_dvm --activity-resolution-test
	./test/test_dvm --activity-launch-test $(BUILD_DIR)/activity-launch.dex

.PHONY: android-fs-layout-test
$(BUILD_DIR)/android-fs-layout-test: test/android_fs_layout_test.c src/lunaria_file.c | $(BUILD_DIR)
	$(CC) -std=c11 -D_GNU_SOURCE -Wall -Wextra $(CPPFLAGS) -Isrc -ffunction-sections -fdata-sections $< src/lunaria_file.c $(UNITY_TEST_GC) -o $@
android-fs-layout-test: $(BUILD_DIR)/android-fs-layout-test
	$<

.PHONY: resolve-info-test
test/test_dvm: test/resolve_info_tests.h
resolve-info-test: test/test_dvm
	./test/test_dvm --resolve-info-test

.PHONY: activity-preferences-test
test/test_dvm: test/activity_preferences_tests.h
activity-preferences-test: test/test_dvm
	./test/test_dvm --activity-preferences-test

.PHONY: keyguard-test
test/test_dvm: test/keyguard_tests.h
keyguard-test: test/test_dvm
	./test/test_dvm --keyguard-test

.PHONY: multi-array-test
test/test_dvm: test/multi_array_tests.h
multi-array-test: test/test_dvm
	./test/test_dvm --multi-array-test

.PHONY: vector-test
test/test_dvm: test/vector_tests.h test/rwlock_tests.h
vector-test: test/test_dvm
	./test/test_dvm --vector-test

.PHONY: adapter-view-test
test/test_dvm: test/adapter_view_tests.h
adapter-view-test: test/test_dvm
	./test/test_dvm --adapter-view-test

.PHONY: adapter-observer-test
test/test_dvm: test/adapter_observer_tests.h
adapter-observer-test: test/test_dvm
	./test/test_dvm --adapter-observer-test

.PHONY: list-view-test
test/test_dvm: test/list_view_tests.h
list-view-test: test/test_dvm
	./test/test_dvm --list-view-test

.PHONY: array-adapter-test
test/test_dvm: test/array_adapter_tests.h test/array_adapter_fixture.h
array-adapter-test: test/test_dvm
	./test/test_dvm --array-adapter-test

.PHONY: array-list-test
test/test_dvm: test/array_list_tests.h
array-list-test: test/test_dvm
	./test/test_dvm --array-list-test

.PHONY: item-click-test
test/test_dvm: test/item_click_tests.h
item-click-test: test/test_dvm
	./test/test_dvm --item-click-test

.PHONY: url-components-test
test/test_dvm: test/url_components_tests.h
url-components-test: test/test_dvm
	./test/test_dvm --url-components-test

.PHONY: dom-test
test/test_dvm: test/dom_tests.h
dom-test: test/test_dvm
	./test/test_dvm --dom-test

.PHONY: sax-test
test/test_dvm: test/sax_tests.h
sax-test: test/test_dvm
	./test/test_dvm --sax-test

.PHONY: http-transport-test
$(BUILD_DIR)/test_http_transport: test/http_transport_test.c src/dvm/dvm_net.c src/dvm/dvm_net.h $(LUNA_OS_OBJ) $(BUILD_DIR)/luna_host.o
	$(CC) -std=c11 -O1 -g -Wall -Wextra -D_GNU_SOURCE $(CPPFLAGS) -Isrc test/http_transport_test.c src/dvm/dvm_net.c $(LUNA_OS_OBJ) $(BUILD_DIR)/luna_host.o $(HOST_WINDOW_LIBS) $(HOST_AUDIO_LIBS) $(HOST_GL_LIBS) $(HOST_CRYPTO_LIBS) -lpthread -o $@
http-transport-test: $(BUILD_DIR)/test_http_transport
	$(BUILD_DIR)/test_http_transport

.PHONY: https-test
test/test_dvm: test/https_tests.h
https-test: test/test_dvm
	./test/test_dvm --https-test

.PHONY: json-accumulate-test
test/test_dvm: test/json_accumulate_tests.h
json-accumulate-test: test/test_dvm
	./test/test_dvm --json-accumulate-test

.PHONY: header-number-test
test/test_dvm: test/header_number_tests.h
header-number-test: test/test_dvm
	./test/test_dvm --header-number-test

.PHONY: date-parse-test
test/test_dvm: test/android_time_tests.h test/orientation_tests.h test/math_round_tests.h test/intent_extras_tests.h

.PHONY: intent-extras-test
intent-extras-test: test/test_dvm
	./test/test_dvm --intent-extras-test

.PHONY: math-round-test
math-round-test: test/test_dvm
	./test/test_dvm --math-round-test

.PHONY: orientation-test
orientation-test: test/test_dvm
	./test/test_dvm --orientation-test
.PHONY: android-time-test
test/test_dvm: test/time_formatter_tests.h
.PHONY: time-formatter-test
test/test_dvm: test/http_params_tests.h
.PHONY: http-params-test
test/test_dvm: test/url_form_tests.h test/http_entity_tests.h
.PHONY: url-form-test http-entity-test
test/test_dvm: test/http_client_tests.h test/http_client_shadow.h
.PHONY: http-client-test
test/test_dvm: test/uri_value_tests.h test/uri_value_fixture.h
.PHONY: uri-value-test
uri-value-test: test/test_dvm
	./test/test_dvm --uri-value-test
http-client-test: test/test_dvm
	./test/test_dvm --http-client-test
url-form-test: test/test_dvm
	./test/test_dvm --url-form-test
http-entity-test: test/test_dvm
	./test/test_dvm --http-entity-test
http-params-test: test/test_dvm
	./test/test_dvm --http-params-test
time-formatter-test: test/test_dvm
	./test/test_dvm --time-formatter-test
android-time-test: test/test_dvm
	./test/test_dvm --android-time-test
test/test_dvm: test/date_parse_tests.h
date-parse-test: test/test_dvm
	./test/test_dvm --date-parse-test

# Download a real Unity APK and extract libunity.so for static-analysis tests.
# Source: Daggerfall Unity Android port (open source, MIT-licensed Unity wrapper)
# https://github.com/Vwing/daggerfall-unity-android
LIBUNITY_APK_URL = https://github.com/Vwing/daggerfall-unity-android/releases/download/v1.1.1.8/dfu-mono-32bit-v1.1.1.8_mods-supported.apk
LIBUNITY_APK     = test/dfu-mono-32bit.apk

fetch-libunity: $(LIBUNITY_APK)
	unzip -jo $(LIBUNITY_APK) "lib/armeabi-v7a/*.so" -d test/
	@printf 'Extracted ARM libraries to test/\n'

$(LIBUNITY_APK):
	sh scripts/download.sh "$(LIBUNITY_APK_URL)" $@

# Auto-extract libunity.so if APK is already present, or download+extract
test/libunity.so: $(LIBUNITY_APK)
	unzip -jo $(LIBUNITY_APK) "lib/armeabi-v7a/libunity.so" -d test/

# ---------------------------------------------------------------------------
# Between-two-worlds (ShutovKS) — Unity IL2CPP ARM32 APK (MIT-licensed game)
# https://github.com/ShutovKS/Between-two-worlds
# ---------------------------------------------------------------------------
BTW_APK_URL = https://github.com/ShutovKS/Between-two-worlds/releases/download/1.0.5/Android_1.0.5.apk
BTW_APK     = test/btw-android.apk

fetch-btw: $(BTW_APK)
	unzip -p $(BTW_APK) "base/lib/armeabi-v7a/libunity.so" > test/btw_libunity.so
	@printf 'Extracted btw libunity.so to test/btw_libunity.so\n'

$(BTW_APK):
	sh scripts/download.sh "$(BTW_APK_URL)" $@

test/btw_libunity.so: $(BTW_APK)
	unzip -p $< "base/lib/armeabi-v7a/libunity.so" > $@

# ---------------------------------------------------------------------------
# Blade & Soul Revolution (UnrealEngineAndroidSamples) — UE4 arm64 APK
# https://github.com/Abhishrut/UnrealEngineAndroidSamples
# ---------------------------------------------------------------------------
BLADE_SOUL_APK_URL = https://raw.githubusercontent.com/Abhishrut/UnrealEngineAndroidSamples/main/Blade%20Soul%20Revolution_v2.00.146.1_apkpure.com.apk
BLADE_SOUL_APK     = test/blade-soul.apk

fetch-blade-soul: $(BLADE_SOUL_APK)
	@printf 'Blade & Soul Revolution APK ready: $(BLADE_SOUL_APK)\n'

$(BLADE_SOUL_APK):
	sh scripts/download.sh "$(BLADE_SOUL_APK_URL)" $@

# ---------------------------------------------------------------------------
# openh264 — the H.264 decoder behind android.media.MediaCodec
#
# Cisco publishes these binaries itself and pays the H.264 patent royalties for
# them, which is what makes them usable here; a decoder we compiled ourselves
# would not carry that.  So the binary is downloaded, never vendored, and
# loaded with dlopen() at run time: no build- or link-time dependency, and an
# emulator without it reports "no decoder" instead of pretending to have one.
# https://github.com/cisco/openh264 — BSD-2-Clause source, binaries per
# http://www.openh264.org/BINARY_LICENSE.txt
# ---------------------------------------------------------------------------
OPENH264_VERSION = 2.5.1

fetch-openh264: $(OPENH264_SO)
	@printf 'openh264 ready: $(OPENH264_SO)\n'

ifeq ($(LUNA_OS_NAME),Linux)
# Optional MediaCodec backend. An existing PIC FFmpeg build may be supplied.
VIDEO_FFMPEG ?= $(BUILD_DIR)/ffmpeg-8.0.1
.PHONY: fetch-video video-decoder-test
fetch-video: runtime/liblunaria_video.so

video-decoder-test: $(BUILD_DIR)/media_image_queue_test
	LD_LIBRARY_PATH="$(abspath runtime)$${LD_LIBRARY_PATH:+:$$LD_LIBRARY_PATH}" $(BUILD_DIR)/media_image_queue_test --hevc

VIDEO_LIBS := $(VIDEO_FFMPEG)/libavcodec/libavcodec.a $(VIDEO_FFMPEG)/libavutil/libavutil.a
$(VIDEO_LIBS) &:
	@mkdir -p "$(VIDEO_FFMPEG)"
	sh scripts/download.sh https://ffmpeg.org/releases/ffmpeg-8.0.1.tar.xz "$(VIDEO_FFMPEG)/source.tar.xz"
	cd "$(VIDEO_FFMPEG)" && echo '05ee0b03119b45c0bdb4df654b96802e909e0a752f72e4fe3794f487229e5a41  source.tar.xz' | sha256sum -c -
	cd "$(VIDEO_FFMPEG)" && tar --no-same-owner --strip-components=1 -xf source.tar.xz
	cd "$(VIDEO_FFMPEG)" && ./configure --disable-everything --disable-programs --disable-doc --disable-network \
	    --disable-avdevice --disable-avfilter --disable-avformat --disable-swresample --disable-swscale \
	    --disable-autodetect --enable-pic --disable-debug --enable-decoder=hevc,h264,vp9,mpeg4 \
	    --enable-parser=hevc,h264,vp9,mpeg4video
	$(MAKE) -C "$(VIDEO_FFMPEG)"

runtime/liblunaria_video.so: src/luna_media_codec.h $(VIDEO_LIBS)
	@mkdir -p runtime
	$(CC) -std=c11 -O2 -fPIC -shared -I"$(VIDEO_FFMPEG)" -DLUNA_VIDEO_IMPLEMENTATION -x c $< -x none -Wl,--exclude-libs,ALL -Wl,-z,defs \
	    $(VIDEO_LIBS) -lm -lpthread -o $@.tmp
	mv -f $@.tmp $@
endif

# The decoders of cats-codec, used with LUNARIA_MEDIA_DECODER=cats. They are
# built from src/thirdparty alone: no FFmpeg and no download. Like any decoder
# we compile ourselves, they carry no H.264/HEVC patent licence.
CATS_DECODER ?= runtime/liblunaria_cats.$(if $(filter Darwin,$(LUNA_OS_NAME)),dylib,$(if $(filter MINGW% MSYS% CYGWIN%,$(LUNA_OS_NAME)),dll,so))
CATS_DECODER_HDR = $(addprefix src/thirdparty/cats_,$(addsuffix .h,thread avc h264 ts mkv simd128 hevc mpeg4v vpx aac mdct yuv))
CATS_DECODER_CFLAGS = -std=c11 -O3 -fPIC -shared -D_GNU_SOURCE -DLUNA_CATS_IMPLEMENTATION
# The Windows module is loaded with LoadLibrary/GetProcAddress, so every entry
# point has to be in its export table. cats_thread.h uses Win32 threads there,
# so -pthread is not wanted, and the CRT/Windows version match the emulator's.
# Elsewhere (Linux, macOS) it is an ordinary shared object.
ifneq (,$(filter MINGW% MSYS% CYGWIN%,$(LUNA_OS_NAME)))
CATS_DECODER_CFLAGS += $(WINDOWS_CRT_FLAGS) -D_WIN32_WINNT=0x0A00 -DWINVER=0x0A00 -Wl,--export-all-symbols
else
CATS_DECODER_CFLAGS += -pthread
endif
# The emulator looks for the module in runtime/ next to itself: on Linux when
# the host has no HEVC decoder, on Windows it carries the video and AAC
# decoders of the package. A plain build and the release packages (make dist,
# make dist-cross-win) therefore build it along with the emulator.
ifneq (,$(filter Linux MINGW% MSYS% CYGWIN%,$(LUNA_OS_NAME)))
$(LUNARIA_BIN): | $(CATS_DECODER)
endif
.PHONY: cats-decoder cats-decoder-test
cats-decoder: $(CATS_DECODER)

$(CATS_DECODER): src/luna_media_codec.h $(CATS_DECODER_HDR)
	@mkdir -p $(@D)
	$(CC) $(CATS_DECODER_CFLAGS) -x c $< -x none -lm -o $@.tmp
	mv -f $@.tmp $@

cats-decoder-test: $(BUILD_DIR)/media_image_queue_test $(CATS_DECODER)
	LUNARIA_MEDIA_DECODER=default LD_LIBRARY_PATH="$(abspath $(dir $(CATS_DECODER)))$${LD_LIBRARY_PATH:+:$$LD_LIBRARY_PATH}" $(BUILD_DIR)/media_image_queue_test --hevc
	LUNARIA_MEDIA_THREADS=$${LUNARIA_MEDIA_THREADS:-4} LUNARIA_MEDIA_DECODER=cats LD_LIBRARY_PATH="$(abspath $(dir $(CATS_DECODER)))$${LD_LIBRARY_PATH:+:$$LD_LIBRARY_PATH}" $(BUILD_DIR)/media_image_queue_test --hevc

OPENH264_DOWNLOAD_SO = $(OPENH264_SO)
ifeq ($(OPENH264_SO),runtime/libopenh264.so)
ifneq ($(OPENH264_CACHED_SO),)
OPENH264_DOWNLOAD_SO = $(OPENH264_CACHED_SO)
$(OPENH264_SO): $(or $(wildcard $(OPENH264_CACHED_SO) $(OPENH264_LEGACY_SO)),$(OPENH264_CACHED_SO))
	mkdir -p "$(dir $@)"
	cp "$<" "$@.tmp" && mv "$@.tmp" "$@"
endif
endif

$(OPENH264_DOWNLOAD_SO):
	@set -e; \
	mkdir -p "$(dir $@)"; \
	tmp=$$(mktemp -d "$@.XXXXXX"); \
	trap 'rm -rf "$$tmp"' EXIT; \
	if [ -s "$@.bz2" ] && bunzip2 -c "$@.bz2" > "$$tmp/decoder"; then \
	    echo "OpenH264: using $@.bz2"; \
	else \
	    sh scripts/download.sh "$(OPENH264_URL)" "$$tmp/decoder.bz2"; \
	    bunzip2 -c "$$tmp/decoder.bz2" > "$$tmp/decoder"; \
	fi; \
	mv "$$tmp/decoder" "$@"; \
	$(RM) "$@.bz2"

# Android framework resources (SDK Platform 31, unmodified): layouts of Java UI
# such as a WebView dialog resolve their ?android:attr/ and @android: references
# against them, so a build or package without them lacks those dialogs.  The
# archive is SHA1-checked by install-framework.sh.
FRAMEWORK_RES = runtime/framework-res/resources.arsc
FRAMEWORK_ZIP ?= $(or $(XDG_CACHE_HOME),$(HOME)/.cache)/lunaria/platform-31_r01.zip

.PHONY: fetch-framework
fetch-framework: $(FRAMEWORK_RES)

$(FRAMEWORK_RES):
	mkdir -p "$(dir $(FRAMEWORK_ZIP))"
	@if [ ! -s "$(FRAMEWORK_ZIP)" ]; then \
	  sh scripts/download.sh https://dl.google.com/android/repository/platform-31_r01.zip "$(FRAMEWORK_ZIP)"; fi
	sh scripts/install-framework.sh "$(FRAMEWORK_ZIP)"

# Aggregate: download all sample APKs used for development / regression.
fetch: fetch-libunity fetch-btw fetch-blade-soul fetch-openh264 fetch-framework

# --- packaging ------------------------------------------------------------
.PHONY: dist-cross-win
# The helper discovers the existing Linux cross-build dependencies and invokes
# the same distribution pipeline as a native UCRT64 build.
dist-cross-win:
	+sh scripts/dist-cross-win.sh "$(MAKE)"

# Linux -> macOS .app (osxcross + rcodesign). MAC_TARGET_ARCH=x86_64 for Intel.
.PHONY: dist-cross-mac dist-cross-macos
dist-cross-mac dist-cross-macos:
	bash scripts/dist-cross-macos.sh "lunaria-$(DIST_DATE)-macos-$(or $(MAC_TARGET_ARCH),arm64)" "$(or $(JOBS),$(shell nproc 2>/dev/null || echo 4))"

#
# A build in this tree finds its shim libraries, its fonts and its host
# libraries because they happen to be where it was built.  `make dist` makes a
# copy that does not depend on any of that: see scripts/make-dist.sh for what
# travels with it and what deliberately does not.
#
# The version is whatever git says, so a tagged build names its tag and an
# untagged one names the commit it came from -- a downloaded archive should be
# able to say what it is.
DIST_VERSION ?= $(shell git describe --tags --always --dirty 2>/dev/null || echo dev)
DIST_ARCH    ?= $(shell uname -m)
ifeq ($(LUNA_OS_NAME),Darwin)
DIST_OS      ?= macos
else ifneq (,$(filter src/lunaria_windows.c,$(LUNA_OS_SRC)))
DIST_OS      ?= windows
else
DIST_OS      ?= linux
endif
# The archive is named for the day it was made, the system and the CPU:
# lunaria-YYYY-MM-DD-linux-x86_64.tar.gz (macos .tar.gz, windows .zip).
# What it was built from is in the app's Info.plist and in git.
DIST_DATE    ?= $(shell date +%Y-%m-%d)
DIST_NAME     = lunaria-$(DIST_DATE)-$(DIST_OS)-$(DIST_ARCH)
DIST_STAGE    = $(BUILD_DIR)/dist/$(DIST_NAME)

# Distribution builds favour execution speed and deliberately carry no debug
# instrumentation.  They use their own object and Dynarmic directories so a
# developer build cannot accidentally be reused merely because its timestamps
# are newer.  Keep the CPU baseline portable; -march=native would make the
# resulting archive fail on older machines of the same architecture.
DIST_OPTFLAGS ?= -O3 -DNDEBUG -flto -fomit-frame-pointer
DIST_CFLAGS   ?= $(DIST_OPTFLAGS) $(WARNINGS) -std=c11
ifeq ($(DIST_OS),macos)
DIST_LDFLAGS  ?= -flto
else ifeq ($(DIST_OS),windows)
DIST_LDFLAGS  ?= -flto -Wl,-O2
else
DIST_LDFLAGS  ?= -flto -Wl,-O2 -Wl,--as-needed
endif
DIST_BUILD_DIR ?= /tmp/lunaria-dist-build/$(DIST_OS)-$(DIST_ARCH)
DIST_DYNARMIC_BUILD ?= $(DIST_BUILD_DIR)/dynarmic

ifeq ($(LUNA_OS_NAME),Darwin)
# Packaging bypasses `all`, so prepare the same host dependencies before
# its recursive build (including musl's ELF ABI headers, absent from macOS).
dist-stage: macos-deps
endif

dist-stage: $(OPENH264_SO) $(FRAMEWORK_RES)
	$(MAKE) -B dist-stage-build \
	    BUILD_DIR="$(DIST_BUILD_DIR)" \
	    DYNARMIC_BUILD="$(DIST_DYNARMIC_BUILD)" \
	    DIST_STAGE="$(DIST_STAGE)" \
	    OPTFLAGS="$(DIST_OPTFLAGS)" \
	    CFLAGS="$(DIST_CFLAGS)" \
	    OPT_LDFLAGS="$(DIST_LDFLAGS)" \
	    SANITIZE= \
	    DYNARMIC_IPO=ON

dist-stage-build: $(LUNARIA_BIN) $(libs) dist-luna-browser
	sh scripts/make-dist.sh "$(DIST_STAGE)" "$(DIST_OS)" "$(DIST_ARCH)" "$(LUNARIA_BIN)" "$(SYSLIB_DIR)" "$(OPENH264_SO)"
ifeq ($(DIST_OS),windows)
# Prefer full guest libs (libm/libc/libz + liblunaria_guest). libm/libc come
# from the build-tools zip; libz/guestlib need an NDK. Fall back to the
# downloadable core rather than failing the whole Windows package.
dist-stage-build: syslib-for-dist
endif

# The WebView engine used when no Chrome is installed, built headless (no
# GLFW window) so the package carries nothing it does not need.  A failure
# here is reported and the package is made without it.  On macOS its EGL is
# ANGLE's from .deps/ (paths made absolute: it builds in its own directory)
# and TLS is the luna_ossl library the emulator links.
ifeq ($(LUNA_OS_NAME),Darwin)
LB_DIST_VARS = LB_GL_LIBS="$(abspath $(MAC_DEPS)/lib/libEGL.dylib) $(abspath $(MAC_DEPS)/lib/libGLESv2.dylib)" \
	LB_CPPFLAGS="-DEGL_NO_PLATFORM_SPECIFIC_TYPES -I$(abspath $(MAC_DEPS)/linux-abi) -I$(abspath $(MAC_DEPS)/khronos/include) -I$(abspath $(LUNA_TLS_DIR)/luna_ossl)"
else
LB_DIST_VARS =
endif
.PHONY: dist-luna-browser
# luna-browser is a POSIX program (dlopen, BSD sockets, poll, fork); it has no
# Windows port, so a Windows distribution ships without it and the emulator
# uses an installed Chromium-family browser for WebView.
dist-luna-browser:
ifeq ($(DIST_OS),windows)
	@echo "dist-luna-browser: skipped (luna-browser has no Windows port)"
else ifeq ($(MACOS_CROSS),1)
	$(MAKE) -C luna-browser -B LB_WINDOW=0 LUNA_UI=$(abspath $(LUNA_UI_DIR)) \
	    CFLAGS="$(DIST_OPTFLAGS) -std=c11 -D_GNU_SOURCE -DEGL_NO_PLATFORM_SPECIFIC_TYPES -I$(MAC_DEPS)/linux-abi -I$(MAC_DEPS)/khronos/include -I$(abspath $(LUNA_TLS_DIR)/luna_ossl)" LDFLAGS="-Wl,-S -Wl,-headerpad_max_install_names" $(LB_DIST_VARS)
else
	-$(MAKE) -C luna-browser -B LB_WINDOW=0 LUNA_UI=$(abspath $(LUNA_UI_DIR)) \
	    OPT="$(DIST_OPTFLAGS)" $(LB_DIST_VARS)
endif

.PHONY: syslib-for-dist
syslib-for-dist:
	@$(MAKE) syslib guestlib || { \
	    echo "syslib: NDK pieces unavailable; packaging downloadable libm+libc only" >&2; \
	    $(MAKE) syslib-core; \
	}

# The archive, next to the sources, ready to upload.  On macOS that is a
# tarball containing the .app bundle, which launches without arguments and asks
# which application to open.
ifeq ($(DIST_OS),macos)
dist: dist-mac
else
dist: dist-stage
endif
ifeq ($(DIST_OS),macos)
	@true
else ifeq ($(DIST_OS),windows)
	$(RM) "$(CURDIR)/$(DIST_NAME).zip"
	cd "$(dir $(DIST_STAGE))" && zip -qr "$(CURDIR)/$(DIST_NAME).zip" "$(DIST_NAME)"
	@echo "$(DIST_NAME).zip"
else
	cd "$(dir $(DIST_STAGE))" && tar czf "$(CURDIR)/$(DIST_NAME).tar.gz" "$(DIST_NAME)"
	@echo "$(DIST_NAME).tar.gz"
endif

# macOS bundle: the native executable launches APKs itself and locates its
# runtime libraries, fonts and keymaps in ../Resources.
MAC_APP = $(BUILD_DIR)/dist/Lunaria.app
dist-mac: dist-stage
	rm -rf "$(MAC_APP)"
	mkdir -p "$(MAC_APP)/Contents/MacOS" "$(MAC_APP)/Contents/Resources"
	cp -R "$(DIST_STAGE)/." "$(MAC_APP)/Contents/Resources/"
	mv "$(MAC_APP)/Contents/Resources/lunaria" "$(MAC_APP)/Contents/MacOS/Lunaria"
	sh scripts/make-icon.sh "$(MAC_APP)/Contents/Resources/Lunaria.icns"
	printf '%s\n' '<?xml version="1.0" encoding="UTF-8"?>' \
	    '<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">' \
	    '<plist version="1.0"><dict>' \
	    '<key>CFBundleName</key><string>Lunaria</string>' \
	    '<key>CFBundleIdentifier</key><string>net.berry-lab.lunaria</string>' \
	    '<key>CFBundleExecutable</key><string>Lunaria</string>' \
	    '<key>CFBundleDisplayName</key><string>Lunaria</string>' \
	    '<key>CFBundleIconFile</key><string>Lunaria</string>' \
	    '<key>LSMinimumSystemVersion</key><string>$(MAC_MIN_VERSION)</string>' \
	    '<key>CFBundlePackageType</key><string>APPL</string>' \
	    '<key>CFBundleShortVersionString</key><string>$(DIST_VERSION)</string>' \
	    '<key>NSHighResolutionCapable</key><true/>' \
	    '</dict></plist>' > "$(MAC_APP)/Contents/Info.plist"
	# The files inside were signed one by one; the bundle itself has to be
	# sealed after it is assembled, or its signature does not cover Info.plist
	# and Resources and macOS refuses it as damaged.
ifeq ($(MACOS_CROSS),1)
	rcodesign sign "$(MAC_APP)"
	@test -s "$(MAC_APP)/Contents/_CodeSignature/CodeResources"
else
	codesign --force --deep --sign - "$(MAC_APP)"
	codesign --verify --deep --strict "$(MAC_APP)"
endif
	rm -f "$(CURDIR)/$(DIST_NAME).tar.gz"
	cd "$(dir $(MAC_APP))" && COPYFILE_DISABLE=1 tar czf "$(CURDIR)/$(DIST_NAME).tar.gz" "$(notdir $(MAC_APP))"
	@echo "$(DIST_NAME).tar.gz"

dist-clean:
	$(RM) -r "$(BUILD_DIR)/dist"
	$(RM) lunaria-*.tar.gz lunaria-*.dmg lunaria-*.zip

.PHONY: llsc-test libc-test primary-mutex-test gl-map-test luna-browser luna-browser-test vulkan-test dist dist-stage dist-stage-build dist-mac dist-clean all pixels-test dl-test jit-speed syslib syslib-core artlib syslib-for-dist guestlib syslib-clean host-all macos-deps x86 x86_64 armeabi armeabi-v7a armeabi-v7a-neon arm64-v8a \
	        clean install install-bin install-lib test net-test dvm-test http-chunked-test regex-test charset-test abi-test \
	        posix-test boot-card-test surface-window-test binary128-test fd-callback-test \
	        thread-start-test mutex-test heap-test heap-core-test icache-sync-test guestmem-test lock-test \
        gil-test \
        fetch fetch-libunity fetch-btw fetch-blade-soul fetch-openh264 fetch-framework \
        dynarmic-build

.PHONY: binder-io-test
binder-io-test: test/test_dvm
	./test/test_dvm --binder-io-test

test/test_dvm: test/binder_io_tests.h test/class_loader_tests.h test/parcel_fd_tests.h


.PHONY: account-options-test
account-options-test: test/test_dvm
	./test/test_dvm --account-options-test

test/test_dvm: test/account_options_tests.h

.PHONY: messenger-ipc-test
messenger-ipc-test: test/test_dvm
	./test/test_dvm --messenger-ipc-test

.PHONY: settings-provider-test
settings-provider-test: test/test_dvm
	./test/test_dvm --settings-provider-test

.PHONY: provider-publication-test
provider-publication-test: test/test_dvm
	./test/test_dvm --provider-publication-test

.PHONY: main-executor-test
main-executor-test: test/test_dvm
	./test/test_dvm --main-executor-test

test/test_dvm: test/main_executor_tests.h

$(eval $(call GUEST_ABI_TEST,gl_clear_texture,test/gl_clear_texture_test.c,$(ABI32_CC),-std=c11))
$(eval $(call GUEST_ABI_TEST,gl_window_rectangles,test/gl_clear_texture_test.c,$(ABI32_CC),-std=c11 -DLUNARIA_TEST_WINDOW_RECTANGLES))
.PHONY: gl-window-rectangles-test
gl-window-rectangles-test: lunaria $(BUILD_DIR)/gl_window_rectangles32.so $(BUILD_DIR)/gl_window_rectangles64.so
	@python3 test/run_guest_results.py $(BUILD_DIR)/gl_window_rectangles32.so $(BUILD_DIR)/gl_window_rectangles64.so

.PHONY: gl-clear-texture-test
gl-clear-texture-test: lunaria $(BUILD_DIR)/gl_clear_texture32.so $(BUILD_DIR)/gl_clear_texture64.so
	@EGL_PLATFORM=surfaceless LUNARIA_PBUFFER=1 python3 test/run_guest_results.py $(BUILD_DIR)/gl_clear_texture32.so $(BUILD_DIR)/gl_clear_texture64.so

$(eval $(call GUEST_ABI_TEST,java_looper_fd,test/java_looper_fd_test.c,$(ABI32_CC),-std=c11))
.PHONY: java-looper-fd-test
java-looper-fd-test: lunaria $(BUILD_DIR)/egl-thread/code/classes.dex $(BUILD_DIR)/java_looper_fd32.so $(BUILD_DIR)/java_looper_fd64.so
	@ANDROID_PACKAGE_CODE_PATH="$(BUILD_DIR)/egl-thread/code" python3 test/run_guest_results.py $(BUILD_DIR)/java_looper_fd32.so $(BUILD_DIR)/java_looper_fd64.so

$(eval $(call GUEST_ABI_TEST,web_services,test/web_services_test.c,$(ABI32_CC),-std=c11))
.PHONY: web-services-test
web-services-test: lunaria $(BUILD_DIR)/egl-thread/code/classes.dex $(BUILD_DIR)/web_services32.so $(BUILD_DIR)/web_services64.so
	@ANDROID_PACKAGE_CODE_PATH="$(BUILD_DIR)/egl-thread/code" python3 test/run_guest_results.py $(BUILD_DIR)/web_services32.so $(BUILD_DIR)/web_services64.so

.PHONY: certs-cache-test
certs-cache-test: $(BUILD_DIR)/test_certs_cache
	$(BUILD_DIR)/test_certs_cache
$(BUILD_DIR)/test_certs_cache: test/certs_cache_test.c src/luna_certs.c src/lunaria_file.h $(LUNA_OS_OBJ) | $(BUILD_DIR)
	$(CC) -std=c11 -g -O1 -D_GNU_SOURCE -Isrc $(CPPFLAGS) test/certs_cache_test.c src/luna_certs.c $(LUNA_OS_OBJ) $(HOST_CRYPTO_LIBS) $(HOST_WINDOW_LIBS) $(HOST_AUDIO_LIBS) $(HOST_SYSTEM_DL_LIBS) $(HOST_GL_LIBS) -lm -o $@

$(eval $(call GUEST_ABI_TEST,jni_direct_buffer_race,test/jni_direct_buffer_race_test.c,$(ABI32_CC),-std=c11))
$(eval $(call GUEST_ABI_TEST,alooper_vsync,test/alooper_vsync_test.c,$(ABI32_CC),-std=c11))
$(eval $(call GUEST_ABI_TEST,mutable_context,test/mutable_context_test.c,$(ABI32_CC),-std=c11))
$(eval $(call GUEST_ABI_TEST,surface_canvas,test/surface_canvas_test.c,$(ABI32_CC),-std=c11))
.PHONY: surface-canvas-test
surface-canvas-test: lunaria $(BUILD_DIR)/egl-thread/code/classes.dex $(BUILD_DIR)/surface_canvas32.so $(BUILD_DIR)/surface_canvas64.so
	@EGL_PLATFORM=surfaceless LUNARIA_PBUFFER=1 ANDROID_PACKAGE_CODE_PATH="$(BUILD_DIR)/egl-thread/code" python3 test/run_guest_results.py $(BUILD_DIR)/surface_canvas32.so $(BUILD_DIR)/surface_canvas64.so
.PHONY: mutable-context-test
mutable-context-test: lunaria $(BUILD_DIR)/egl-thread/code/classes.dex $(BUILD_DIR)/mutable_context32.so $(BUILD_DIR)/mutable_context64.so
	@ANDROID_PACKAGE_CODE_PATH="$(BUILD_DIR)/egl-thread/code" python3 test/run_guest_results.py $(BUILD_DIR)/mutable_context32.so $(BUILD_DIR)/mutable_context64.so
.PHONY: alooper-vsync-test
alooper-vsync-test: lunaria $(BUILD_DIR)/alooper_vsync32.so $(BUILD_DIR)/alooper_vsync64.so
	@python3 test/run_guest_results.py $(BUILD_DIR)/alooper_vsync32.so $(BUILD_DIR)/alooper_vsync64.so
.PHONY: jni-direct-buffer-race-test
jni-direct-buffer-race-test: lunaria $(BUILD_DIR)/egl-thread/code/classes.dex $(BUILD_DIR)/jni_direct_buffer_race32.so $(BUILD_DIR)/jni_direct_buffer_race64.so
	@ANDROID_PACKAGE_CODE_PATH="$(BUILD_DIR)/egl-thread/code" python3 test/run_guest_results.py $(BUILD_DIR)/jni_direct_buffer_race32.so $(BUILD_DIR)/jni_direct_buffer_race64.so

.PHONY: aac-encoder-test native-codec-test
aac-encoder-test: $(BUILD_DIR)/aac_encoder_test
	ASAN_OPTIONS=detect_leaks=0 $<

native-codec-test: $(BUILD_DIR)/native_codec_test
	ASAN_OPTIONS=detect_leaks=0 $<

$(BUILD_DIR)/aac_encoder_test: test/aac_encoder_test.c src/luna_media_codec.h src/lunaria_os.h | $(BUILD_DIR)
	$(CC) -std=c11 -D_GNU_SOURCE -g -O1 -Wall -Wextra -Werror -Wpedantic $(DVM_TEST_SAN) -Isrc test/aac_encoder_test.c -ldl -lpthread -lm -o $@

$(BUILD_DIR)/native_codec_test: test/native_codec_test.c src/luna_media_codec.h src/lunaria_os.h | $(BUILD_DIR)
	$(CC) -std=c11 -D_GNU_SOURCE -g -O1 -Wall -Wextra -Werror -Wpedantic $(DVM_TEST_SAN) -Isrc test/native_codec_test.c -ldl -lpthread -lm -o $@

$(BUILD_DIR)/ndk_media_codec64.so: test/ndk_media_codec_test.c src/luna_media_codec.h | $(BUILD_DIR)
	clang -target aarch64-linux-gnu -fPIC -shared -nostdlib -nostdlibinc -ffreestanding -O1 -fuse-ld=lld -Isrc -Wl,--unresolved-symbols=ignore-all -std=c11 -Wall -Wextra -Werror $< -o $@

$(BUILD_DIR)/ndk_media_codec32.so: test/ndk_media_codec_test.c src/luna_media_codec.h | $(BUILD_DIR)
	clang -target armv7a-linux-gnueabihf -mfloat-abi=softfp -fPIC -shared -nostdlib -nostdlibinc -ffreestanding -O1 -fuse-ld=lld -Isrc -Wl,--unresolved-symbols=ignore-all -std=c11 -Wall -Wextra -Werror $< -o $@

.PHONY: ndk-media-codec-test
ndk-media-codec-test: lunaria $(BUILD_DIR)/ndk_media_codec64.so $(BUILD_DIR)/ndk_media_codec32.so
	LUNARIA_PACKAGES=none python3 test/run_guest_results.py $(BUILD_DIR)/ndk_media_codec64.so $(BUILD_DIR)/ndk_media_codec32.so

$(BUILD_DIR)/ndk_media_extractor64.so: test/ndk_media_extractor_test.c test/video_fixture.h src/luna_media_codec.h | $(BUILD_DIR)
	clang -target aarch64-linux-gnu -fPIC -shared -nostdlib -nostdlibinc -ffreestanding -O1 -fuse-ld=lld -Isrc -Wl,--unresolved-symbols=ignore-all -std=c11 -Wall -Wextra -Werror $< -o $@

$(BUILD_DIR)/ndk_media_extractor32.so: test/ndk_media_extractor_test.c test/video_fixture.h src/luna_media_codec.h | $(BUILD_DIR)
	clang -target armv7a-linux-gnueabihf -mfloat-abi=softfp -fPIC -shared -nostdlib -nostdlibinc -ffreestanding -O1 -fuse-ld=lld -Isrc -Wl,--unresolved-symbols=ignore-all -std=c11 -Wall -Wextra -Werror $< -o $@

.PHONY: ndk-media-extractor-test
ndk-media-extractor-test: lunaria $(BUILD_DIR)/ndk_media_extractor64.so $(BUILD_DIR)/ndk_media_extractor32.so
	LUNARIA_PACKAGES=none python3 test/run_guest_results.py $(BUILD_DIR)/ndk_media_extractor64.so $(BUILD_DIR)/ndk_media_extractor32.so

$(BUILD_DIR)/guest_log_buffer64.so: test/guest_log_buffer.c | $(BUILD_DIR)
	clang -target aarch64-linux-gnu -fPIC -shared -nostdlib -nostdlibinc -ffreestanding -O1 -fuse-ld=lld -Isrc -Wl,--unresolved-symbols=ignore-all -std=c11 -Wall -Wextra -Werror $< -o $@

$(BUILD_DIR)/guest_log_buffer32.so: test/guest_log_buffer.c | $(BUILD_DIR)
	clang -target armv7a-linux-gnueabihf -mfloat-abi=softfp -fPIC -shared -nostdlib -nostdlibinc -ffreestanding -O1 -fuse-ld=lld -Isrc -Wl,--unresolved-symbols=ignore-all -std=c11 -Wall -Wextra -Werror $< -o $@

.PHONY: guest-log-buffer-test
guest-log-buffer-test: lunaria $(BUILD_DIR)/guest_log_buffer64.so $(BUILD_DIR)/guest_log_buffer32.so
	LUNARIA_PACKAGES=none python3 test/run_guest_results.py $(BUILD_DIR)/guest_log_buffer64.so $(BUILD_DIR)/guest_log_buffer32.so
	@set -e; for abi in 64 32; do \
	    output="$(BUILD_DIR)/guest_log_buffer$$abi.out"; \
	    rg -q -F 'b=3 p=5 t=buffer-test' "$$output"; \
	    rg -q -F 'i=42 text=hello wide=123456789abcdef0 real=3.25 tail=73' "$$output"; \
	    rg -q -F 'b=4 p=6 t=buffer-write] literal %s unchanged' "$$output"; \
	    rg -q -F 't=write-test] literal %d unchanged' "$$output"; \
	    rg -q -F 't=dlsym-write] guest logging backend' "$$output"; \
	    rg -q -F 'i=42 wide=123456789abcdef0 real=3.25 tail=73' "$$output"; \
	    echo "ARM$$abi liblog buffer/varargs: PASS"; \
	done

$(BUILD_DIR)/guest_motion_axis64.so: test/guest_motion_axis.c | $(BUILD_DIR)
	clang -target aarch64-linux-gnu -fPIC -shared -nostdlib -nostdlibinc -ffreestanding -O1 -fuse-ld=lld -Isrc -Wl,--unresolved-symbols=ignore-all -std=c11 -Wall -Wextra -Werror $< -o $@

$(BUILD_DIR)/guest_motion_axis32.so: test/guest_motion_axis.c | $(BUILD_DIR)
	clang -target armv7a-linux-gnueabihf -mfloat-abi=softfp -fPIC -shared -nostdlib -nostdlibinc -ffreestanding -O1 -fuse-ld=lld -Isrc -Wl,--unresolved-symbols=ignore-all -std=c11 -Wall -Wextra -Werror $< -o $@

.PHONY: guest-motion-axis-test
guest-motion-axis-test: lunaria $(BUILD_DIR)/guest_motion_axis64.so $(BUILD_DIR)/guest_motion_axis32.so test/abi_pkg/classes.dex test/abi_pkg/classes2.dex
	ANDROID_PACKAGE_CODE_PATH="$(abspath test/abi_pkg)" LUNARIA_PACKAGES=none python3 test/run_guest_results.py $(BUILD_DIR)/guest_motion_axis64.so $(BUILD_DIR)/guest_motion_axis32.so

$(BUILD_DIR)/jni-array-writeback/code/classes.dex: test/make_jni_array_writeback_dex.py test/make_dex.py
	python3 test/make_jni_array_writeback_dex.py $@

$(BUILD_DIR)/jni_array_writeback64.so: test/jni_array_writeback_test.c | $(BUILD_DIR)
	clang -target aarch64-linux-gnu -fPIC -shared -nostdlib -nostdlibinc -ffreestanding -O1 -fuse-ld=lld -Isrc -Wl,--unresolved-symbols=ignore-all -std=c11 -Wall -Wextra -Werror $< -o $@

$(BUILD_DIR)/jni_array_writeback32.so: test/jni_array_writeback_test.c | $(BUILD_DIR)
	clang -target armv7a-linux-gnueabihf -mfloat-abi=softfp -fPIC -shared -nostdlib -nostdlibinc -ffreestanding -O1 -fuse-ld=lld -Isrc -Wl,--unresolved-symbols=ignore-all -std=c11 -Wall -Wextra -Werror $< -o $@

.PHONY: jni-array-writeback-test
jni-array-writeback-test: lunaria $(BUILD_DIR)/jni-array-writeback/code/classes.dex $(BUILD_DIR)/jni_array_writeback64.so $(BUILD_DIR)/jni_array_writeback32.so
	ANDROID_PACKAGE_CODE_PATH="$(BUILD_DIR)/jni-array-writeback/code" LUNARIA_PACKAGES=none python3 test/run_guest_results.py $(BUILD_DIR)/jni_array_writeback64.so $(BUILD_DIR)/jni_array_writeback32.so

$(BUILD_DIR)/upstream-43ef/code/classes.dex: test/make_upstream_43ef_dex.py test/make_dex.py
	python3 test/make_upstream_43ef_dex.py $@

$(BUILD_DIR)/upstream_43ef64.so: test/upstream_43ef_test.c | $(BUILD_DIR)
	clang -target aarch64-linux-gnu -fPIC -shared -nostdlib -nostdlibinc -ffreestanding -O1 -fuse-ld=lld -Isrc -Wl,--unresolved-symbols=ignore-all -std=c11 -Wall -Wextra -Werror $< -o $@

$(BUILD_DIR)/upstream_43ef32.so: test/upstream_43ef_test.c | $(BUILD_DIR)
	clang -target armv7a-linux-gnueabihf -mfloat-abi=softfp -fPIC -shared -nostdlib -nostdlibinc -ffreestanding -O1 -fuse-ld=lld -Isrc -Wl,--unresolved-symbols=ignore-all -std=c11 -Wall -Wextra -Werror $< -o $@

.PHONY: upstream-43ef-test
upstream-43ef-test: lunaria $(BUILD_DIR)/upstream-43ef/code/classes.dex $(BUILD_DIR)/upstream_43ef64.so $(BUILD_DIR)/upstream_43ef32.so
	ANDROID_PACKAGE_CODE_PATH="$(BUILD_DIR)/upstream-43ef/code" LUNARIA_PACKAGES=none python3 test/run_guest_results.py $(BUILD_DIR)/upstream_43ef64.so $(BUILD_DIR)/upstream_43ef32.so

$(BUILD_DIR)/raster_jobs_test: test/raster_jobs_test.c src/dvm/dvm_lib.h | $(BUILD_DIR)
	$(CC) -std=c11 -O2 -g -Wall -Wextra -Werror $(DVM_TEST_SAN) -Isrc $< -lpthread -o $@

.PHONY: raster-jobs-test raster-render-test
raster-jobs-test: $(BUILD_DIR)/raster_jobs_test
	$(BUILD_DIR)/raster_jobs_test

raster-render-test: test/test_dvm
	./test/test_dvm --raster-render-test

$(BUILD_DIR)/file_read_cache_test: test/file_read_cache_test.c src/lunaria_file.h | $(BUILD_DIR)
	$(CC) -std=c11 -D_GNU_SOURCE -O2 -g -Wall -Wextra -Werror $(DVM_TEST_SAN) -Isrc $< -o $@

.PHONY: file-read-cache-test
file-read-cache-test: $(BUILD_DIR)/file_read_cache_test
	$(BUILD_DIR)/file_read_cache_test

# Fixed-capacity queue and concurrent admission regression.
test/test_dvm: test/array_queue_tests.h

.PHONY: charset-stream-test
charset-stream-test: $(BUILD_DIR)/test_charset_stream
	$(BUILD_DIR)/test_charset_stream
$(BUILD_DIR)/test_charset_stream: test/charset_stream_test.c src/dvm/charset.c src/dvm/dvm_lib.h | $(BUILD_DIR)
	$(CC) -std=c11 -D_GNU_SOURCE -O1 -g $(DVM_TEST_SAN) -Isrc test/charset_stream_test.c src/dvm/charset.c $(HOST_CHARSET_LIBS) -lm -o $@

# Channel adapters and real PrintStream ownership/encoding.
test/test_dvm: test/print_stream_tests.h

# Actual Linux initial-stack consumption by ELF entrypoints on both ABIs.
$(BUILD_DIR)/exec-stack-root64/data/local/tmp/stack-probe: test/atfork_test.c | $(BUILD_DIR)
	mkdir -p $(dir $@)
	clang -target aarch64-linux-gnu -fPIE -ffreestanding -nostdlib -O1 -fuse-ld=lld \
	    -DEXEC_STACK_IMAGE -Wl,-pie,--no-dynamic-linker,-e,_start $< -o $@
$(BUILD_DIR)/exec-stack-root32/data/local/tmp/stack-probe: test/atfork_test.c | $(BUILD_DIR)
	mkdir -p $(dir $@)
	clang -target armv7a-linux-gnueabi -fPIE -ffreestanding -nostdlib -O1 -fuse-ld=lld \
	    -DEXEC_STACK_IMAGE -Wl,-pie,--no-dynamic-linker,-e,_start $< -o $@
$(BUILD_DIR)/exec-stack-driver64.so: test/atfork_test.c | $(BUILD_DIR)
	$(ABI64_CC) -DEXEC_STACK_DRIVER $< -o $@
$(BUILD_DIR)/exec-stack-driver32.so: test/atfork_test.c | $(BUILD_DIR)
	$(ABI32_CC) -DEXEC_STACK_DRIVER $< -o $@
.PHONY: exec-stack-test
exec-stack-test: lunaria $(BUILD_DIR)/exec-stack-root64/data/local/tmp/stack-probe $(BUILD_DIR)/exec-stack-root32/data/local/tmp/stack-probe $(BUILD_DIR)/exec-stack-driver64.so $(BUILD_DIR)/exec-stack-driver32.so
	@set -e; for abi in 64 32; do \
	    env LUNARIA_GUEST_ROOT=$(abspath $(BUILD_DIR)/exec-stack-root)$$abi LUNARIA_PBUFFER=1 LUNARIA_AUDIO_MUTE=1 \
	        python3 test/run_guest_results.py $(BUILD_DIR)/exec-stack-driver$$abi.so; \
	    grep -q '^exec-stack-image RESULT PASS' $(BUILD_DIR)/exec-stack-driver$$abi.out; \
	    grep -q 'system returned 5888; RESULT PASS' $(BUILD_DIR)/exec-stack-driver$$abi.out; \
	done

$(eval $(call GUEST_ABI_TEST,guest-inotify,test/guest_inotify_test.c,$(ABI32_CC),-std=c11))
.PHONY: guest-inotify-test
guest-inotify-test: lunaria $(BUILD_DIR)/guest-inotify32.so $(BUILD_DIR)/guest-inotify64.so
	@python3 test/run_guest_results.py $(BUILD_DIR)/guest-inotify32.so $(BUILD_DIR)/guest-inotify64.so

.PHONY: vorbis-test
vorbis-test: test/vorbis_test.c src/thirdparty/cats_vorbis.h | $(BUILD_DIR)
	$(CC) -std=c11 $(OPTFLAGS) $(CPPFLAGS) -D_GNU_SOURCE $< -lm -o $(BUILD_DIR)/vorbis_test
	$(BUILD_DIR)/vorbis_test

# Everything that links $(HOST_CRYPTO_LIBS) needs the archive built first.
LUNA_TLS_USERS = runtime/libjvm.so $(LUNARIA_BIN) $(BUILD_DIR)/test_apk_signers test/test_dvm test/test_boot_card \
	test/test_http_chunked test/test_tls_socket $(BUILD_DIR)/test_network_switch $(DES_CBC_TEST) \
	$(BUILD_DIR)/test_http_transport $(BUILD_DIR)/test_certs_cache
$(LUNA_TLS_USERS): $(LUNA_TLS_LIB)

# Objects that include <openssl/...> now include luna_ossl's headers.
$(BUILD_DIR)/arm_exec.o $(BUILD_DIR)/ios_macho.o $(BUILD_DIR)/luna_certs.o $(JVM_INPUTS): $(LUNA_TLS_HDR)

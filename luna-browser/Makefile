# luna-browser — luna-ui + QuickJS web engine
#
#   make                 the browser: a window when GLFW is installed, plus the
#                        headless modes (CDP pipe, --screenshot, --dump-dom)
#   make LB_WINDOW=0     headless only
#   make LB_NO_TLS=1     without TLS (no https)
#   make LB_NO_ZLIB=1    without zlib (no gzip/deflate bodies)
#   make test            headless self-tests

CC       ?= cc
# The release build passes the target OS when cross-compiling.
LUNA_OS_NAME ?= $(shell uname -s)
LUNA_UI  ?= ../../luna-ui
# Objects and the program; both can go elsewhere (make BUILD=/tmp/lb OUT=/tmp/lb/luna-browser).
BUILD    ?= build
OUT      ?= luna-browser
QJS      := third_party/quickjs
OPT      ?= -O2
CFLAGS   ?= $(OPT) -g
CFLAGS   += -std=c11 -D_GNU_SOURCE
WARN     := -Wall -Wextra -Wno-unused-parameter -Wno-sign-compare \
            -Wno-missing-field-initializers
# A packaged build inherits -Wpedantic; dlsym() results are function pointers
# (POSIX requires the cast) and the embedded JS is one long string literal.
WARN     += -Wno-pedantic -Wno-overlength-strings
# Where EGL comes from: the system's, or ANGLE's on macOS (the emulator's own
# Makefile passes its HOST_GL_LIBS and include flags for a packaged build).
ifeq ($(LUNA_OS_NAME),Darwin)
LB_DEPS ?= $(abspath ../.deps)
ifneq ($(wildcard $(LB_DEPS)/lib/libEGL.dylib),)
LB_GL_LIBS  ?= $(LB_DEPS)/lib/libEGL.dylib $(LB_DEPS)/lib/libGLESv2.dylib -Wl,-rpath,$(LB_DEPS)/lib
LB_CPPFLAGS ?= -DEGL_NO_PLATFORM_SPECIFIC_TYPES -I$(LB_DEPS)/khronos/include
endif
endif
LB_GL_LIBS ?= -lEGL
CFLAGS   += $(LB_CPPFLAGS)
LIBS     := $(LB_GL_LIBS) -ldl -lm -lpthread

ifeq ($(LUNA_OS_NAME),Darwin)
LB_WINDOW ?= $(shell test -f ../.deps/lib/libglfw3.a && echo 1 || echo 0)
endif
LB_WINDOW ?= $(shell pkg-config --exists glfw3 2>/dev/null && echo 1 || echo 0)
ifeq ($(LB_WINDOW),1)
CFLAGS   += -DLB_WINDOW
ifeq ($(LUNA_OS_NAME),Darwin)
# GLFW (lunaria's .deps/, or LB_GLFW_*) with an EGL context: the page renders
# through ANGLE, and the window must use the same GL.
LB_GLFW_CFLAGS ?= -I$(abspath ../.deps/glfw/include)
LB_GLFW_LIBS   ?= $(abspath ../.deps/lib/libglfw3.a)
CFLAGS   += -DLUNA_UI_BACKEND_GLFW $(LB_GLFW_CFLAGS)
LIBS     += $(LB_GLFW_LIBS) -framework Cocoa -framework IOKit -framework QuartzCore
else
LIBS     += $(shell pkg-config --libs glfw3 2>/dev/null || echo -lglfw)
endif
endif
ifeq ($(LB_NO_TLS),1)
CFLAGS   += -DLB_NO_TLS
else
# TLS is luna_ossl on Mbed TLS (../src/thirdparty), built here unless LB_SSL_LIBS names an archive.
LB_TLS_DIR  ?= ../src/thirdparty
CFLAGS   += -I$(LB_TLS_DIR)/luna_ossl
LB_TLS_HDR  := $(wildcard $(LB_TLS_DIR)/luna_ossl/*.h $(LB_TLS_DIR)/luna_ossl/openssl/*.h)
LB_TLS_CSRC := $(wildcard $(LB_TLS_DIR)/mbedtls/library/*.c) $(wildcard $(LB_TLS_DIR)/luna_ossl/lo_*.c)
LB_TLS_OBJ  := $(patsubst $(LB_TLS_DIR)/%.c,$(BUILD)/tls/%.o,$(LB_TLS_CSRC))
ifndef LB_SSL_LIBS
LB_SSL_LIBS := $(BUILD)/libluna_tls.a
LB_TLS_DEP  := $(BUILD)/libluna_tls.a
endif
LIBS     += $(LB_SSL_LIBS)
endif

ifeq ($(LB_NO_ZLIB),1)
CFLAGS   += -DLB_NO_ZLIB
else
LIBS     += -lz
endif

# iconv (legacy page encodings) is a library of its own on macOS; AudioToolbox
# plays sound there (ALSA is opened at run time on Linux).
# WOFF 2 decoding uses CoreText and CoreFoundation even without a window.
ifeq ($(LUNA_OS_NAME),Darwin)
LIBS     += -liconv -framework AudioToolbox -framework CoreFoundation -framework CoreText
endif

LB_ICU ?= $(shell pkg-config --exists icu-i18n 2>/dev/null && echo 1 || echo 0)
ifeq ($(LB_ICU),1)
CFLAGS   += -DLB_ICU $(shell pkg-config --cflags icu-i18n)
LIBS     += $(shell pkg-config --libs icu-i18n icu-uc)
endif

QJS_SRC  := $(QJS)/quickjs.c $(QJS)/libregexp.c $(QJS)/libunicode.c \
            $(QJS)/cutils.c $(QJS)/dtoa.c
QJS_OBJ  := $(patsubst $(QJS)/%.c,$(BUILD)/qjs/%.o,$(QJS_SRC))
QJS_DEFS := -DCONFIG_VERSION=\"$(shell cat $(QJS)/VERSION)\" -D_GNU_SOURCE -fwrapv

all: $(OUT)

# What the objects were built for: the target, the compiler and the flags.  The
# file changes only when one of those does, and every object depends on it, so
# objects left by another target, by a packaged (-flto) build or by a build
# against a system OpenSSL are never linked into this one.
CONFIG := $(CC) $(shell $(CC) -dumpmachine) | $(OPT) | $(CFLAGS) | $(LDFLAGS) | $(LIBS) | $(QJS_DEFS)
STAMP  := $(BUILD)/config
$(shell mkdir -p $(BUILD))
$(STAMP): FORCE
	@printf '%s\n' '$(subst ','\'',$(CONFIG))' > $@.new; \
	if cmp -s $@.new $@; then rm -f $@.new; else mv -f $@.new $@; fi
FORCE:
.PHONY: FORCE

$(BUILD)/qjs/%.o: $(QJS)/%.c $(STAMP)
	@mkdir -p $(dir $@)
	$(CC) $(OPT) -g $(QJS_DEFS) -w -c $< -o $@

# The script prelude, as a C string literal.
$(BUILD)/luna-browser.js.h: luna-browser.js
	@mkdir -p $(BUILD)
	sed -e 's/\\/\\\\/g' -e 's/"/\\"/g' -e 's/^/"/' -e 's/$$/\\n"/' $< > $@

# The loading animation (a 4-frame sprite sheet), as a C initialiser.
$(BUILD)/run_cat.png.h: run_cat.png
	@mkdir -p $(BUILD)
	od -An -v -tx1 $< | sed -e 's/ \([0-9a-f][0-9a-f]\)/0x\1,/g' > $@

# Translations of the text field menu (pages themselves are never translated).
LANG_CSV := $(wildcard $(LUNA_UI)/lang/luna-ui.csv)
LANG_LIB :=
LANG_OUT := $(BUILD)/luna-lang.h
-include $(LUNA_UI)/lang/lang.mk

$(BUILD)/luna-browser.o: luna-browser.c lb_media.h $(BUILD)/luna-browser.js.h $(BUILD)/run_cat.png.h $(wildcard $(LUNA_UI)/*.h) $(LB_TLS_HDR) Makefile $(STAMP) $(LANG_HEADER)
	$(CC) $(CFLAGS) $(LANG_FLAGS) $(WARN) -I$(BUILD) -I$(QJS) -I../src -I$(LUNA_UI) -c $< -o $@

# Playback and its decoders (cats-codec), built once: hot loops, hence -O3.
$(BUILD)/lb_media.o: lb_media.h ../src/luna_media_codec.h $(wildcard ../src/thirdparty/cats_*.h) $(STAMP)
	$(CC) $(CFLAGS) -O3 $(WARN) -Wno-unused-function -Wno-missing-braces -DLB_MEDIA_IMPLEMENTATION -x c -c lb_media.h -o $@

$(BUILD)/tls/%.o: $(LB_TLS_DIR)/%.c $(LB_TLS_HDR) Makefile $(STAMP)
	@mkdir -p $(dir $@)
	$(CC) $(OPT) -std=gnu11 -fPIC -ffunction-sections -fdata-sections -w -I$(LB_TLS_DIR)/mbedtls/include -I$(LB_TLS_DIR)/mbedtls/library -I$(LB_TLS_DIR)/luna_ossl -c $< -o $@

$(BUILD)/libluna_tls.a: $(LB_TLS_OBJ)
	$(RM) $@
	$(AR) rcs $@ $^

$(OUT): $(BUILD)/luna-browser.o $(BUILD)/lb_media.o $(QJS_OBJ) $(LB_TLS_DEP) $(STAMP)
	$(CC) $(CFLAGS) $(LDFLAGS) $(BUILD)/luna-browser.o $(BUILD)/lb_media.o $(QJS_OBJ) -o $@ $(LIBS)

test: mutation-observer-test xhr-lifecycle-test form-navigation-test page-resources-test page-loading-test script-dom-test http-framing-test document-layout-test css-robust-test text-edit-test image-loading-test media-test request-body-test late-styles-test shared-requests-test dynamic-import-test

late-styles-test: luna-browser
	python3 test/late_styles.py

shared-requests-test: luna-browser
	python3 test/shared_requests.py

dynamic-import-test: luna-browser
	python3 test/dynamic_import.py

request-body-test: luna-browser
	python3 test/request_body.py

media-test: luna-browser
	python3 test/media.py

script-dom-test: luna-browser
	python3 test/script_dom.py

document-layout-test: luna-browser
	python3 test/document_layout.py

text-edit-test: luna-browser
	python3 test/text_edit.py

css-robust-test: luna-browser
	python3 test/css_robust.py

http-framing-test: luna-browser
	python3 test/http_framing.py

image-loading-test: luna-browser
	python3 test/image_loading.py

clean:
	rm -rf $(BUILD) $(OUT)

.PHONY: all test script-dom-test http-framing-test document-layout-test css-robust-test text-edit-test image-loading-test media-test request-body-test late-styles-test shared-requests-test dynamic-import-test clean

page-loading-test: luna-browser
	python3 test/page_loading.py

.PHONY: page-loading-test

page-resources-test: luna-browser
	python3 test/page_resources.py

.PHONY: page-resources-test

form-navigation-test: luna-browser
	python3 test/form_navigation.py

.PHONY: form-navigation-test

xhr-lifecycle-test: luna-browser
	python3 test/xhr_lifecycle.py

.PHONY: xhr-lifecycle-test

mutation-observer-test: luna-browser
	python3 test/mutation_observer.py

.PHONY: mutation-observer-test

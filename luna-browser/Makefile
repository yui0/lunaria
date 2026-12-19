# luna-browser — luna-ui + QuickJS web engine
#
#   make                 the browser: a window when GLFW is installed, plus the
#                        headless modes (CDP pipe, --screenshot, --dump-dom)
#   make LB_WINDOW=0     headless only
#   make LB_NO_TLS=1     without TLS (no https)
#   make LB_NO_ZLIB=1    without zlib (no gzip/deflate bodies)
#   make test            headless self-tests

CC       ?= cc
LUNA_UI  ?= ../../luna-ui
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
LB_GL_LIBS ?= -lEGL
CFLAGS   += $(LB_CPPFLAGS)
LIBS     := $(LB_GL_LIBS) -ldl -lm -lpthread

ifeq ($(shell uname -s),Darwin)
LB_WINDOW ?= $(shell test -f ../.deps/lib/libglfw3.a && echo 1 || echo 0)
endif
LB_WINDOW ?= $(shell pkg-config --exists glfw3 2>/dev/null && echo 1 || echo 0)
ifeq ($(LB_WINDOW),1)
CFLAGS   += -DLB_WINDOW
ifeq ($(shell uname -s),Darwin)
# GLFW (lunaria's .deps/, or LB_GLFW_*) with an EGL context: the page renders
# through ANGLE, and the window must use the same GL.
LB_GLFW_CFLAGS ?= -I$(abspath ../.deps/glfw/include)
LB_GLFW_LIBS   ?= $(abspath ../.deps/lib/libglfw3.a)
CFLAGS   += -DLUNA_UI_BACKEND_GLFW $(LB_GLFW_CFLAGS)
LIBS     += $(LB_GLFW_LIBS) -framework Cocoa -framework IOKit -framework CoreFoundation -framework QuartzCore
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
LB_TLS_CSRC := $(wildcard $(LB_TLS_DIR)/mbedtls/library/*.c) $(wildcard $(LB_TLS_DIR)/luna_ossl/lo_*.c)
LB_TLS_OBJ  := $(patsubst $(LB_TLS_DIR)/%.c,build/tls/%.o,$(LB_TLS_CSRC))
ifndef LB_SSL_LIBS
LB_SSL_LIBS := build/libluna_tls.a
LB_TLS_DEP  := build/libluna_tls.a
endif
LIBS     += $(LB_SSL_LIBS)
endif

ifeq ($(LB_NO_ZLIB),1)
CFLAGS   += -DLB_NO_ZLIB
else
LIBS     += -lz
endif

LB_ICU ?= $(shell pkg-config --exists icu-i18n 2>/dev/null && echo 1 || echo 0)
ifeq ($(LB_ICU),1)
CFLAGS   += -DLB_ICU $(shell pkg-config --cflags icu-i18n)
LIBS     += $(shell pkg-config --libs icu-i18n icu-uc)
endif

QJS_SRC  := $(QJS)/quickjs.c $(QJS)/libregexp.c $(QJS)/libunicode.c \
            $(QJS)/cutils.c $(QJS)/dtoa.c
QJS_OBJ  := $(patsubst $(QJS)/%.c,build/qjs/%.o,$(QJS_SRC))
QJS_DEFS := -DCONFIG_VERSION=\"$(shell cat $(QJS)/VERSION)\" -D_GNU_SOURCE -fwrapv

all: luna-browser

build/qjs/%.o: $(QJS)/%.c
	@mkdir -p $(dir $@)
	$(CC) $(OPT) -g $(QJS_DEFS) -w -c $< -o $@

# The script prelude, as a C string literal.
build/luna-browser.js.h: luna-browser.js
	@mkdir -p build
	sed -e 's/\\/\\\\/g' -e 's/"/\\"/g' -e 's/^/"/' -e 's/$$/\\n"/' $< > $@

# The loading animation (a 4-frame sprite sheet), as a C initialiser.
build/run_cat.png.h: run_cat.png
	@mkdir -p build
	od -An -v -tx1 $< | sed -e 's/ \([0-9a-f][0-9a-f]\)/0x\1,/g' > $@

build/luna-browser.o: luna-browser.c build/luna-browser.js.h build/run_cat.png.h $(wildcard $(LUNA_UI)/*.h)
	$(CC) $(CFLAGS) $(WARN) -Ibuild -I$(QJS) -I../src -I$(LUNA_UI) -c $< -o $@

build/tls/%.o: $(LB_TLS_DIR)/%.c $(wildcard $(LB_TLS_DIR)/luna_ossl/*.h)
	@mkdir -p $(dir $@)
	$(CC) $(OPT) -std=gnu11 -fPIC -ffunction-sections -fdata-sections -w -I$(LB_TLS_DIR)/mbedtls/include -I$(LB_TLS_DIR)/mbedtls/library -I$(LB_TLS_DIR)/luna_ossl -c $< -o $@

build/libluna_tls.a: $(LB_TLS_OBJ)
	$(RM) $@
	$(AR) rcs $@ $^

luna-browser: build/luna-browser.o $(QJS_OBJ) $(LB_TLS_DEP)
	$(CC) $(CFLAGS) $(LDFLAGS) build/luna-browser.o $(QJS_OBJ) -o $@ $(LIBS)

test: mutation-observer-test xhr-lifecycle-test form-navigation-test page-resources-test page-loading-test script-dom-test http-framing-test document-layout-test css-robust-test text-edit-test image-loading-test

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
	rm -rf build luna-browser

.PHONY: all test script-dom-test http-framing-test document-layout-test css-robust-test text-edit-test image-loading-test clean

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

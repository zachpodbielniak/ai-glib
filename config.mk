# config.mk - Build configuration for ai-glib
#
# Copyright (C) 2025
# SPDX-License-Identifier: AGPL-3.0-or-later

# Project information
PROJECT_NAME = ai-glib
VERSION_MAJOR = 0
VERSION_MINOR = 32
VERSION_MICRO = 0
VERSION = $(VERSION_MAJOR).$(VERSION_MINOR).$(VERSION_MICRO)
PACKAGE_BUGREPORT = https://gitlab.com/zachpodbielniak/ai-glib/-/issues

# Installation paths
PREFIX ?= /usr/local
INCLUDEDIR ?= $(PREFIX)/include
LIBDIR ?= $(PREFIX)/lib
PKGCONFIGDIR = $(LIBDIR)/pkgconfig

# Compiler settings
CC = gcc
AR = ar
CSTD = -std=gnu89
WARNINGS = -Wall -Wextra -Wno-unused-parameter -Wformat=2 -Wshadow
CFLAGS_BASE = $(CSTD) $(WARNINGS) -fPIC

# pkg-config dependencies
PKG_DEPS = glib-2.0 gobject-2.0 gio-2.0 libsoup-3.0 json-glib-1.0 libxml-2.0 gio-unix-2.0 libdex-1 gstreamer-1.0 gstreamer-app-1.0

# A Homebrew pkg-config earlier on PATH sees its own GTK and misses the
# system json-glib that the public headers include. Searching both trees
# lets one invocation resolve every .pc file, so a GUI object is not
# compiled with toolkit flags and without -I/usr/include/json-glib-1.0.
PKG_CONFIG ?= pkg-config
PKG_CONFIG_PATH := $(shell $(PKG_CONFIG) --variable=pc_path $(PKG_CONFIG)):/usr/lib64/pkgconfig:/usr/lib/pkgconfig:/usr/share/pkgconfig:$(PKG_CONFIG_PATH)
export PKG_CONFIG_PATH

# Get flags from pkg-config
PKG_CFLAGS := $(shell $(PKG_CONFIG) --cflags $(PKG_DEPS))
# -lm is explicit rather than from pkg-config: nothing in PKG_DEPS pulls it,
# and ai_embedding_cosine() needs sqrt(). Linking the shared library happened
# to succeed without it -- an unresolved symbol in a .so is only a problem at
# load time -- and the failure surfaced instead as ai-tui failing to link,
# which points nowhere near the cause.
PKG_LIBS := $(shell $(PKG_CONFIG) --libs $(PKG_DEPS)) -lm

# yaml-glib (bundled under deps/yaml-glib, built as static lib).
# Always built with its own conventions; not affected by parent DEBUG.
# yaml-glib's build splits output by type (build/release/, build/debug/)
# and ships the archive with an API-version suffix. We pin to release
# since this static lib is only used at compile-time.
# ncursesw, for the `ai-tui` front-end only.
#
# Optional on purpose: the library itself has no terminal dependency, and a
# machine without ncurses should still build everything else. When it is
# missing, ai-tui is dropped from the binaries with a notice rather than
# failing the build.
NCURSES_DEPS = ncursesw
HAVE_NCURSES := $(shell $(PKG_CONFIG) --exists $(NCURSES_DEPS) && echo 1 || echo 0)

ifeq ($(HAVE_NCURSES),1)
NCURSES_CFLAGS := $(shell $(PKG_CONFIG) --cflags $(NCURSES_DEPS)) \
                  $(shell $(PKG_CONFIG) --cflags gio-unix-2.0)
NCURSES_LIBS := $(shell $(PKG_CONFIG) --libs $(NCURSES_DEPS)) \
                $(shell $(PKG_CONFIG) --libs gio-unix-2.0)
endif

# gdk-pixbuf, for the pictures ai-tui shows on terminals that can.
# Optional: without it a kitty still shows PNG, and everything else is a
# line of text.
PIXBUF_DEPS = gdk-pixbuf-2.0
HAVE_PIXBUF := $(shell $(PKG_CONFIG) --exists $(PIXBUF_DEPS) 2>/dev/null && echo 1 || echo 0)
ifeq ($(HAVE_PIXBUF),1)
PIXBUF_CFLAGS := $(shell $(PKG_CONFIG) --cflags $(PIXBUF_DEPS)) -DHAVE_PIXBUF
PIXBUF_LIBS := $(shell $(PKG_CONFIG) --libs $(PIXBUF_DEPS))
endif

# gtk4 + libadwaita, for the `ai-gui` desktop client only.
#
# Optional for the same reason ncursesw is: the library itself has no
# toolkit dependency, and a headless machine must still build everything
# else. When they are missing, ai-gui is dropped with a notice rather
# than failing the build. Nothing in LIB_SOURCES ever links these --
# keeping the toolkit out of libai-glib is what lets a daemon, an Emacs
# module or a server embed the library.
GTK_PKG_DEPS = gtk4 libadwaita-1
HAVE_GTK := $(shell $(PKG_CONFIG) --exists $(GTK_PKG_DEPS) && echo 1 || echo 0)

ifeq ($(HAVE_GTK),1)
GTK_CFLAGS := $(shell $(PKG_CONFIG) --cflags $(GTK_PKG_DEPS))
GTK_LIBS   := $(shell $(PKG_CONFIG) --libs $(GTK_PKG_DEPS))
endif

# webkitgtk-6.0, for the pages an agent may show in ai-gui
# (gui/ai-gui-html.c). Optional: without it a page is its text.
# HAVE_WEBKIT=0 builds without it even where it is installed.
WEBKIT_PKG_DEPS = webkitgtk-6.0
HAVE_WEBKIT ?= $(shell $(PKG_CONFIG) --exists $(WEBKIT_PKG_DEPS) && echo 1 || echo 0)

ifeq ($(HAVE_GTK)$(HAVE_WEBKIT),11)
GTK_CFLAGS += $(shell $(PKG_CONFIG) --cflags $(WEBKIT_PKG_DEPS)) -DAI_GUI_HAVE_WEBKIT
GTK_LIBS   += $(shell $(PKG_CONFIG) --libs $(WEBKIT_PKG_DEPS))
endif

# onnxruntime, for AiOnnxSpeakerEmbedder: speaker voiceprints computed in
# process instead of by a service.
#
# Optional, like ncurses and GTK: without it the type still exists and says
# it is unavailable, so the public API and the GIR do not change with the
# build. HAVE_ONNXRUNTIME=0 builds without it even where it is installed.
ONNXRUNTIME_DEPS = libonnxruntime
HAVE_ONNXRUNTIME ?= $(shell $(PKG_CONFIG) --exists $(ONNXRUNTIME_DEPS) && echo 1 || echo 0)

ifeq ($(HAVE_ONNXRUNTIME),1)
PKG_CFLAGS += $(shell $(PKG_CONFIG) --cflags $(ONNXRUNTIME_DEPS)) -DAI_HAVE_ONNXRUNTIME
PKG_LIBS   += $(shell $(PKG_CONFIG) --libs $(ONNXRUNTIME_DEPS))
endif

# jansson, used only by tests/test-cursor-jansson.c: it links ai-glib next
# to jansson to prove the two libraries' shared names do not clash.
#
# Optional: without it that one test is skipped. HAVE_JANSSON=0 skips it
# even where jansson is installed.
JANSSON_DEPS = jansson
HAVE_JANSSON ?= $(shell $(PKG_CONFIG) --exists $(JANSSON_DEPS) && echo 1 || echo 0)

ifeq ($(HAVE_JANSSON),1)
JANSSON_LIBS := $(shell $(PKG_CONFIG) --libs $(JANSSON_DEPS))
endif

MCP_GLIB_DIR = deps/mcp-glib
MCP_GLIB_STATIC = $(MCP_GLIB_DIR)/build/libmcp-glib-1.0.a
MCP_GLIB_CFLAGS = -I$(MCP_GLIB_DIR)/src

YAML_GLIB_DIR = deps/yaml-glib
YAML_GLIB_STATIC = $(YAML_GLIB_DIR)/build/release/libyaml-glib-1.0.a
YAML_GLIB_CFLAGS = -I$(YAML_GLIB_DIR)/src
YAML_GLIB_LIBS = $(YAML_GLIB_STATIC) $(shell $(PKG_CONFIG) --libs yaml-0.1)

# ---- Build directories ----

BUILDDIR := build
DEBUG    ?= 0

ifeq ($(DEBUG),1)
    BUILD_TYPE := debug
    CFLAGS_OPT  = -O0 -g3 -DDEBUG
else
    BUILD_TYPE := release
    CFLAGS_OPT  = -O2 -DNDEBUG
endif

OUTDIR := $(BUILDDIR)/$(BUILD_TYPE)
OBJDIR := $(OUTDIR)/obj
BUILD_FLAGS_STAMP := $(OUTDIR)/.build-flags

# ---- Build options (opt-in toggles) ----

ASAN ?= 0
UBSAN ?= 0
GIR  ?= 0

ifeq ($(ASAN),1)
    CFLAGS_SAN = -fsanitize=address -fno-omit-frame-pointer
    LDFLAGS_SAN = -fsanitize=address
endif

ifeq ($(UBSAN),1)
    CFLAGS_SAN += -fsanitize=undefined
    LDFLAGS_SAN += -fsanitize=undefined
endif

# Source and test directories
SRCDIR = src
TESTDIR = tests
EXAMPLEDIR = examples
BINDIR = bin
GUIDIR = gui
DATADIR = data
DOCSDIR = docs

# Combined flags. -I$(OUTDIR) picks up the per-build-type generated headers
# (config.h, ai-version.h) so a release build never compiles against the
# debug-tree's headers or vice versa.
CFLAGS = $(CFLAGS_BASE) $(CFLAGS_OPT) $(CFLAGS_SAN) $(PKG_CFLAGS) \
         $(YAML_GLIB_CFLAGS) $(MCP_GLIB_CFLAGS) \
         -DAI_GLIB_COMPILATION \
         -DAI_VERSION_MAJOR=$(VERSION_MAJOR) \
         -DAI_VERSION_MINOR=$(VERSION_MINOR) \
         -DAI_VERSION_MICRO=$(VERSION_MICRO) \
         -I$(SRCDIR) -I$(OUTDIR) -Ideps/webrtc-vad/include

LDFLAGS = $(LDFLAGS_SAN) $(MCP_GLIB_STATIC) $(YAML_GLIB_LIBS) $(PKG_LIBS)

# Freeze the build-wide values before any target-specific additions (ncurses
# for ai-tui) are applied. These are what the incremental-build signature
# records.
BUILD_CONFIG_CFLAGS := $(CFLAGS)
BUILD_CONFIG_LDFLAGS := $(LDFLAGS)

# Library names
LIB_NAME = lib$(PROJECT_NAME)-1.0
LIB_SHARED = $(OUTDIR)/$(LIB_NAME).so.$(VERSION)
LIB_SONAME = $(LIB_NAME).so.$(VERSION_MAJOR)
LIB_STATIC = $(OUTDIR)/$(LIB_NAME).a

# GObject Introspection (opt-in: build with GIR=1)
GIR_SCANNER  = g-ir-scanner
GIR_COMPILER = g-ir-compiler
GIR_NAMESPACE = AiGlib
GIR_VERSION = 1.0
GIR_FILE = $(OUTDIR)/$(GIR_NAMESPACE)-$(GIR_VERSION).gir
TYPELIB_FILE = $(OUTDIR)/$(GIR_NAMESPACE)-$(GIR_VERSION).typelib

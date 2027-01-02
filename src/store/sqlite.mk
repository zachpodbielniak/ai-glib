# sqlite3, for AiThreadIndex's full-text index and for reading opencode's
# session store.
#
# Optional, like onnxruntime: without it both types still exist, the index
# searches by scanning and the opencode reader says it is unavailable, so the
# public API and the GIR do not change with the build. HAVE_SQLITE=0 builds
# without it even where it is installed.
#
# Included after config.mk, whose frozen BUILD_CONFIG_* values are what the
# incremental build compares; they are extended here for the same reason.
SQLITE_DEPS = sqlite3
HAVE_SQLITE ?= $(shell $(PKG_CONFIG) --exists $(SQLITE_DEPS) && echo 1 || echo 0)

ifeq ($(HAVE_SQLITE),1)
SQLITE_CFLAGS := $(shell $(PKG_CONFIG) --cflags $(SQLITE_DEPS)) -DAI_HAVE_SQLITE
SQLITE_LIBS   := $(shell $(PKG_CONFIG) --libs $(SQLITE_DEPS))
PKG_CFLAGS += $(SQLITE_CFLAGS)
PKG_LIBS   += $(SQLITE_LIBS)
BUILD_CONFIG_CFLAGS  += $(SQLITE_CFLAGS)
BUILD_CONFIG_LDFLAGS += $(SQLITE_LIBS)
endif

# Copyright (c) 2025 Preston Brown <pbrown@brown-house.net>
# SPDX-License-Identifier: GPL-3.0-or-later
#
# HelixScreen UI Prototype - Main Makefile
# LVGL 9 + SDL2 simulator with modular build system
#
# ⚠️ CRITICAL: Always use 'make' - NEVER invoke gcc/g++ directly!
# The build system handles:
#   - Dependency management (libhv, lvgl, SDL2)
#   - Platform detection (macOS vs Linux)
#   - Parallel builds (auto-fixes 'make -j' to use correct core count)
#   - Patch application for multi-display support
#
# Common commands:
#   make -j       # Parallel incremental build (auto-detects cores)
#   make build    # Clean build from scratch
#   make help     # Show all available targets
#
# See: docs/devel/DEVELOPMENT.md for complete build instructions

# Use bash for all shell commands (needed for [[ ]] and read -n)
SHELL := /bin/bash

# ENABLE_* flags given on the command line accept 1/0, true/false, on/off and empty.
include mk/enable-flags.mk

# GNU make >= 4.2 (the $(file ...) function). An older make parses this file
# without complaint and silently skips every $(file) call: the test-link
# response file is never written, so a link either dies on a missing @-file or
# runs against the manifest the last 4.2+ build left behind. macOS ships
# /usr/bin/make as GNU 3.81 and Homebrew installs 4.x only as `gmake`, so this
# is the loud version of a failure that is otherwise indistinguishable from a
# stale build.
ifneq ($(shell test "$(firstword $(subst ., ,$(MAKE_VERSION)))" -gt 4 -o \( "$(firstword $(subst ., ,$(MAKE_VERSION)))" -eq 4 -a "$(word 2,$(subst ., ,$(MAKE_VERSION)))" -ge 2 \) && echo ok),ok)
$(error GNU make >= 4.2 required, this is $(MAKE_VERSION). On macOS use `gmake`.)
endif

# Delete a target if its recipe fails. Without this, a failed link can leave a
# truncated/0-byte output (e.g. helix-tests) on disk with a newer mtime than its
# prerequisites — the next `make` then treats the broken artifact as up-to-date
# and never rebuilds it, so the only recovery is a manual `rm`. Deleting the
# half-written target on failure makes the next invocation retry cleanly.
.DELETE_ON_ERROR:

# Build verbosity control
# Use 'make V=1' to see full compiler commands
V ?= 0
ifeq ($(V),0)
    Q := @
    ECHO := @echo
else
    Q :=
    ECHO := @true
endif

# Color output - auto-detect terminal capabilities
# Disable with NO_COLOR=1 or when running in non-terminal environments
ifndef NO_COLOR
    # Auto-detect if terminal supports colors
    # Check if Make is running interactively (stdin is a TTY) AND stderr is a TTY
    # This disables colors when output is piped (stdout redirect) or in non-interactive contexts
    # Note: We can't check stdout directly from $(shell) because it's redirected to capture output
    TERM_SUPPORTS_COLOR := $(shell \
        if [ -t 0 ] && [ -t 2 ] && [ -n "$$TERM" ] && [ "$$TERM" != "dumb" ]; then \
            echo 1; \
        else \
            echo 0; \
        fi)

    ifeq ($(TERM_SUPPORTS_COLOR),1)
        BOLD := $(shell printf '\033[1m')
        RED := $(shell printf '\033[31m')
        GREEN := $(shell printf '\033[32m')
        YELLOW := $(shell printf '\033[33m')
        BLUE := $(shell printf '\033[34m')
        MAGENTA := $(shell printf '\033[35m')
        CYAN := $(shell printf '\033[36m')
        RESET := $(shell printf '\033[0m')
    else
        # Terminal doesn't support colors - disable
        BOLD :=
        RED :=
        GREEN :=
        YELLOW :=
        BLUE :=
        MAGENTA :=
        CYAN :=
        RESET :=
    endif
else
    # NO_COLOR=1 explicitly set
    BOLD :=
    RED :=
    GREEN :=
    YELLOW :=
    BLUE :=
    MAGENTA :=
    CYAN :=
    RESET :=
endif

# Compilers - auto-detect or use environment variables
# Priority: environment variables > clang (if working) > gcc
#
# On some Linux distros (e.g., Arch with GCC 15), Clang may fail to find
# GCC's libstdc++ headers, causing "#include_next <stdlib.h>" errors.
# We test-compile to detect this and auto-fallback to GCC.

# Helper to test if a C++ compiler can use the standard library
# Returns "ok" on success, empty on failure
# We test #include <cstdlib> because that's where clang+libstdc++ breaks on some systems
HASH := \#
define test_cxx_stdlib
$(shell printf '$(HASH)include <cstdlib>\n' | $(1) -x c++ -std=c++17 -fsyntax-only - 2>/dev/null && echo ok)
endef

# Yocto mode: bitbake passes CC/CXX/AR/LD/STRIP/RANLIB on the make command line
# with full paths and machine flags baked in. Skip host-toolchain autodetect
# and ccache wrapping — bitbake manages its own caching upstream.
ifneq ($(PLATFORM_TARGET),yocto)

ifeq ($(origin CC),default)
    ifneq ($(shell command -v clang 2>/dev/null),)
        CC := clang
    else ifneq ($(shell command -v gcc 2>/dev/null),)
        CC := gcc
    else
        $(error No C compiler found. Install clang or gcc)
    endif
endif

ifeq ($(origin CXX),default)
    # Try clang++ first
    ifneq ($(shell command -v clang++ 2>/dev/null),)
        # Test if clang++ can actually compile C++ with stdlib
        ifeq ($(call test_cxx_stdlib,clang++),ok)
            CXX := clang++
        else ifneq ($(shell command -v g++ 2>/dev/null),)
            # clang selects the newest GCC installation it can find and takes
            # libstdc++ from there, so a gcc-N without a matching libstdc++-N-dev
            # leaves it unable to link. Usually fixable, and worth fixing: the
            # sanitizer jobs are clang, so a working local clang is the only way
            # to reproduce them here.
            CXX := g++
            CC := gcc
            $(info Note: clang++ cannot link C++ here, using g++ instead)
            $(info   Usually a missing libstdc++-<N>-dev for the newest installed gcc.)
            $(info   Diagnose: clang++ -v -xc++ /dev/null -o /dev/null 2>&1 | grep "Selected GCC")
            $(info   Fix: install that libstdc++-<N>-dev, or pass --gcc-install-dir=/usr/lib/gcc/<triple>/<N>)
        else
            # No g++ available, try clang++ anyway and let it fail with a clear error
            CXX := clang++
        endif
    else ifneq ($(shell command -v g++ 2>/dev/null),)
        CXX := g++
    else
        $(error No C++ compiler found. Install clang++ or g++)
    endif
endif

# Set RANLIB if not defined (needed for wpa_supplicant build on Linux)
ifeq ($(origin RANLIB),undefined)
    RANLIB := ranlib
endif

# Ccache integration - auto-detect and use if available (10x faster rebuilds)
# CI passes CC="ccache gcc" and CXX="ccache g++" already; wrapping a compiler that is
# already wrapped runs ccache on ccache, which fails. Each compiler is checked on its
# own because an environment may wrap one and not the other.
CCACHE := $(shell command -v ccache 2>/dev/null)
ifneq ($(CCACHE),)
    ifneq ($(notdir $(firstword $(CC))),ccache)
        CC := ccache $(CC)
    endif
    ifneq ($(notdir $(firstword $(CXX))),ccache)
        CXX := ccache $(CXX)
    endif
endif

endif # PLATFORM_TARGET != yocto

# DEPFLAGS and the depfiles helper every .d include goes through
include mk/depfiles.mk

# Optimization level: -O2 by default, override with OPT=0 or OPT=1 for faster builds
# 'make dev' sets OPT=0 automatically (~2x faster compilation)
OPT ?= 2
# Debug info level. ASAN links of this tree need multiple GB at -g2; DBGLEVEL=0
# keeps the symbol table (which is what ASAN frames resolve from) without DWARF.
DBGLEVEL ?= 2

# Project source flags - warnings enabled, strict mode optional
# Use WERROR=1 to treat warnings as errors (for CI or `make strict`)
# -D_FORTIFY_SOURCE=2: compile-time + runtime bounds checking for memcpy/sprintf/etc
# -fstack-protector-strong: stack canaries on functions with local arrays/alloca
# Note: _FORTIFY_SOURCE requires optimization (-O1+), so disable it at -O0
#
# Yocto mode: bitbake's CFLAGS/CXXFLAGS already include --sysroot, -march,
# optimization, and security flags. Append our project flags with += instead
# of clobbering. -Wno-psabi silences the ARM parameter-passing ABI-change
# notes that appear on cortex-a7 hard-float cross builds.
ifeq ($(PLATFORM_TARGET),yocto)
    CFLAGS += -std=c11 -Wall -Wextra -D_GNU_SOURCE -Wno-psabi
    CXXFLAGS += -std=c++17 -Wall -Wextra -Wno-psabi
else
    CFLAGS := -std=c11 -Wall -Wextra -O$(OPT) -g$(DBGLEVEL) -D_GNU_SOURCE -fno-omit-frame-pointer -fstack-protector-strong
    CXXFLAGS := -std=c++17 -Wall -Wextra -O$(OPT) -g$(DBGLEVEL) -fno-omit-frame-pointer -fstack-protector-strong
    ifneq ($(OPT),0)
        CFLAGS += -D_FORTIFY_SOURCE=2
        CXXFLAGS += -D_FORTIFY_SOURCE=2
    endif
endif

# The project is C++17. GCC rejects some C++20 features outright (a defaulted
# operator==; older GCC also a structured binding captured by a lambda) where
# clang only warns, so clang refuses them too and a native build catches what
# every cross build would. What GCC takes stays a warning: designated initializers,
# and (clang 21 and later) a variadic macro called with no variadic argument.
ifneq ($(findstring clang,$(shell $(CXX) --version 2>/dev/null | head -n 1)),)
    CXXFLAGS += -Werror=c++20-extensions -Wno-error=c++20-designator
    ifneq ($(shell $(CXX) -Werror=unknown-warning-option -Wno-error=variadic-macro-arguments-omitted -x c++ -fsyntax-only /dev/null 2>/dev/null && echo yes),)
        CXXFLAGS += -Wno-error=variadic-macro-arguments-omitted
    endif
endif

# Version information (read from VERSION.txt file)
# Format: MAJOR.MINOR.PATCH following Semantic Versioning 2.0.0
# NOTE: Must use .txt extension to avoid shadowing C++20 <version> header on macOS
#       (macOS filesystem is case-insensitive, so VERSION would match <version>)
HELIX_VERSION := $(shell cat VERSION.txt 2>/dev/null || echo "0.0.0")
# The numeric fields come from the version's core triple, with any prerelease or
# build suffix cut off first, so each reaches its translation unit as a plain
# number. docs_url() in helix_version.h builds the versioned documentation path
# from HELIX_VERSION_MAJOR and HELIX_VERSION_MINOR.
HELIX_VERSION_CORE := $(firstword $(subst +, ,$(firstword $(subst -, ,$(HELIX_VERSION)))))
HELIX_VERSION_MAJOR := $(word 1,$(subst ., ,$(HELIX_VERSION_CORE)))
HELIX_VERSION_MINOR := $(word 2,$(subst ., ,$(HELIX_VERSION_CORE)))
HELIX_VERSION_PATCH := $(word 3,$(subst ., ,$(HELIX_VERSION_CORE)))
# The short git hash is produced by scripts/gen-git-hash.sh into a generated
# header, not read here: a make variable would be a second source of the same
# value, free to drift from the one the binary actually reports.

# Installer script filename (single source of truth for Makefile packaging + C++ extraction)
INSTALLER_FILENAME := install.sh

# Add version defines to compiler flags.
#
# HELIX_GIT_HASH is deliberately NOT here. Everything in this list lands on
# every translation unit's command line, and ccache's direct mode hashes that
# command line, so a value that changes every commit invalidates the whole
# project's cache on every push. The rest only move at release, which is why
# they are safe to keep global. The hash goes through a generated header that
# reaches one object instead. See scripts/gen-git-hash.sh and $(GIT_HASH_H).
VERSION_DEFINES := -DHELIX_VERSION=\"$(HELIX_VERSION)\" \
                   -DHELIX_VERSION_MAJOR=$(HELIX_VERSION_MAJOR) \
                   -DHELIX_VERSION_MINOR=$(HELIX_VERSION_MINOR) \
                   -DHELIX_VERSION_PATCH=$(HELIX_VERSION_PATCH) \
                   -DINSTALLER_FILENAME=\"$(INSTALLER_FILENAME)\"
CFLAGS += $(VERSION_DEFINES)
CXXFLAGS += $(VERSION_DEFINES)

# Strict mode: -Werror plus additional useful warnings
ifeq ($(WERROR),1)
    CFLAGS += -Werror -Wconversion -Wshadow -Wno-error=deprecated-declarations
    CXXFLAGS += -Werror -Wconversion -Wshadow -Wno-error=deprecated-declarations
endif

# Address Sanitizer support for debugging heap corruption
# Usage: make SANITIZE=address (native), or `make pi-asan-docker` (cross).
# We only DEFINE the flag variable here; mk/cross.mk applies it after
# TARGET_CFLAGS and SUBMODULE_CFLAGS have been merged so LVGL, helix-xml,
# and other in-tree subprojects get instrumented too. _FORTIFY_SOURCE is
# disabled in this mode because it conflicts with ASAN's libc wrappers.
ifeq ($(SANITIZE),address)
    SANITIZE_FLAGS := -fsanitize=address -fno-omit-frame-pointer
    CFLAGS := $(filter-out -D_FORTIFY_SOURCE=2,$(CFLAGS))
    CXXFLAGS := $(filter-out -D_FORTIFY_SOURCE=2,$(CXXFLAGS))
endif

# Thread Sanitizer, for the other half of the problem space: ASAN finds the
# corruption, TSAN finds the unsynchronized access that caused it. Added while
# chasing #1198, whose glibc abort is detected during a ThumbnailCache eviction
# that runs on both the main thread and HttpExecutor workers (#1202).
#
# Usage: make SANITIZE=thread
#
# NOT combinable with SANITIZE=address — the two runtimes are mutually
# exclusive, and asking for both silently gets you neither.
ifeq ($(SANITIZE),thread)
    SANITIZE_FLAGS := -fsanitize=thread -fno-omit-frame-pointer
    CFLAGS := $(filter-out -D_FORTIFY_SOURCE=2,$(CFLAGS))
    CXXFLAGS := $(filter-out -D_FORTIFY_SOURCE=2,$(CXXFLAGS))
endif

# Submodule flags - suppress warnings from third-party code we don't control
# Uses -w to completely silence warnings (cleaner build output)
# Note: No DEPFLAGS for submodules - we don't track their internal dependencies
SUBMODULE_CFLAGS := -std=c11 -O2 -g$(DBGLEVEL) -D_GNU_SOURCE -w
SUBMODULE_CXXFLAGS := -std=c++17 -O2 -g$(DBGLEVEL) -w

# XML create-cost profiling in lib/helix-xml (lv_xml.c). Counts component
# creates and separates expat/SAX time from element-handler time, which is the
# only way to tell parsing apart from widget building: XML_Parse drives the
# handlers, so one timer around it measures both.
#
# Dev-build only, and OFF even there. It reads the clock on every element, which
# distorts what it is measuring, and logs every 25 creates. Turn it on for a
# measurement run, not for everyday work:
#   make ENABLE_XML_PROFILE=yes
#
# make does not track compiler flags, so toggling this rebuilds nothing on its
# own — delete the object too:
#   rm -f build/obj/helix-xml/src/xml/lv_xml.o
ENABLE_XML_PROFILE ?= no
ifeq ($(ENABLE_XML_PROFILE),yes)
    SUBMODULE_CFLAGS += -DLV_XML_PROFILE=1
endif

# Platform detection (needed early for conditional compilation)
UNAME_S := $(shell uname -s)

# Cross-compilation support (must come early to override CC/CXX)
# Use TARGET=pi or TARGET=ad5m for cross-compilation
include mk/cross.mk

# Font tier lists (must come after cross.mk sets FONT_TIERS, before FONT_SRCS)
include mk/fonts.mk

# Remote build support (build on fast Linux host, retrieve binaries)
include mk/remote.mk

# Directories
SRC_DIR := src
INC_DIR := include
# BUILD_DIR, BIN_DIR, OBJ_DIR may be set by cross.mk for cross-compilation
# Only set defaults if not already defined
BUILD_DIR ?= build

# Native sanitizer builds need their own object tree, the same way cross.mk
# suffixes BUILD_SUBDIR with -asan/-tsan. Without this, `make SANITIZE=address`
# on an already-built tree finds every object up to date and only RELINKS them:
# the result is a binary with zero __asan symbols that passes everything,
# because it was never instrumented. That silently cost a full debugging pass
# on prestonbrown/helixscreen#960.
#
# BIN_DIR is deliberately NOT suffixed. mk/tests.mk computes TEST_ASAN_BIN from
# BIN_DIR in the PARENT make (where SANITIZE is unset) and passes only
# OBJ_DIR down, so moving BIN_DIR here would have the sub-make build into a
# directory the parent is not looking in. The app binary is therefore still
# replaced in place — but it is genuinely instrumented, which is the part that
# matters. Pass BIN_DIR=... explicitly to keep both.
ifeq ($(SANITIZE),address)
    OBJ_DIR ?= $(BUILD_DIR)/obj-asan
endif
ifeq ($(SANITIZE),thread)
    OBJ_DIR ?= $(BUILD_DIR)/obj-tsan
endif
# Coverage builds need their own object tree for exactly the reason above: an
# uninstrumented object that is already up to date would be relinked, not
# recompiled, and it emits no .gcda at all. The resulting report reads as "these
# lines were never executed" for every file make decided to skip.
ifeq ($(COVERAGE),1)
    OBJ_DIR ?= $(BUILD_DIR)/obj-cov
endif
ifeq ($(COVMAP),1)
    OBJ_DIR ?= $(BUILD_DIR)/obj-covmap
endif
ifeq ($(MUTANTS),1)
    OBJ_DIR ?= $(BUILD_DIR)/obj-mutants
endif

BIN_DIR ?= $(BUILD_DIR)/bin
OBJ_DIR ?= $(BUILD_DIR)/obj

# Objects are invalidated by a change to the flags they were built with, not only
# by a change to their sources. The path is fixed here beside OBJ_DIR because the
# rules naming it are read before CXXFLAGS is final; mk/rules.mk writes contents.
FLAGS_STAMP := $(OBJ_DIR)/.build-flags
# Created empty here, before the first rule naming it is parsed. A prerequisite
# that neither exists nor has a rule makes make discard the whole pattern rule,
# and every rule naming this stamp shares that one file record --
# so an object not already on disk reports "No rule to make target" instead. Only
# a build with no $(OBJ_DIR) yet is affected, which is why CI sees it and an
# incremental tree never does. mk/rules.mk fills in the flag text below.
$(shell mkdir -p $(OBJ_DIR); [ -e $(FLAGS_STAMP) ] || : > $(FLAGS_STAMP))

# $(eval $(call write_flags_stamp,STAMP,TEXT_VAR)): rewrite STAMP with the value
# of TEXT_VAR when it differs, so objects naming STAMP rebuild on a flag change.
# The dry-run, concurrency and creation rules are explained at $(FLAGS_STAMP) in
# mk/rules.mk.
define write_flags_stamp
$$(shell mkdir -p $$(dir $(1)); [ -e $(1) ] || : > $(1))
ifeq ($$(findstring n,$$(firstword -$$(MAKEFLAGS)))$$(findstring q,$$(firstword -$$(MAKEFLAGS))),)
FLAGS_STAMP_TMP := $(1).new.$$(shell echo $$$$PPID)
$$(file >$$(FLAGS_STAMP_TMP),$$($(2)))
$$(shell cmp -s $$(FLAGS_STAMP_TMP) $(1) || mv -f $$(FLAGS_STAMP_TMP) $(1); rm -f $$(FLAGS_STAMP_TMP))
else ifneq ($$(file <$(1)),$$($(2)))
.PHONY: $(1)
endif
endef

# LVGL
LVGL_DIR := lib/lvgl
# LVGL config discovery. Defined here (not further down) so it can travel inside
# $(LVGL_INC): every flag set that compiles LVGL-dependent code then reaches
# lv_conf.h via -I. (project root) + -DLV_CONF_INCLUDE_SIMPLE, instead of LVGL's
# fragile '#include "../../lv_conf.h"' fallback. That fallback resolves only by
# accident in a normal checkout and not at all wherever lib/lvgl does not sit two
# levels below the tree holding lv_conf.h, which takes out the splash,
# display-backend and watchdog sub-builds with it.
# Carrying it in LVGL_INC means new LVGL sub-builds inherit correct discovery
# automatically rather than each having to remember to append $(LV_CONF).
LV_CONF := -DLV_CONF_INCLUDE_SIMPLE
# Use -isystem to suppress warnings from third-party headers in strict mode
LVGL_INC := -isystem $(LVGL_DIR) -isystem $(LVGL_DIR)/src -I. $(LV_CONF)
# Add GLAD include path for desktop OpenGL ES (SDL) builds only.
# DRM+EGL builds use system EGL/GLES2 headers directly — GLAD's stub headers
# shadow them (define include guards but emit no types when LV_USE_OPENGLES=0).
ifeq ($(ENABLE_OPENGLES),yes)
  ifneq ($(DISPLAY_BACKEND),drm)
    LVGL_INC += -isystem $(LVGL_DIR)/src/drivers/opengles/glad/include
  endif
endif
# Exclude XML and expat sources from LVGL — those are now in lib/helix-xml
LVGL_SRCS := $(filter-out $(wildcard $(LVGL_DIR)/src/xml/*.c $(LVGL_DIR)/src/xml/parsers/*.c $(LVGL_DIR)/src/libs/expat/*.c),$(sort $(shell find $(LVGL_DIR)/src -name "*.c" 2>/dev/null)))
LVGL_OBJS := $(patsubst $(LVGL_DIR)/%.c,$(OBJ_DIR)/lvgl/%.o,$(LVGL_SRCS))

# When OpenGL ES is enabled, the shader asset file uses C++11 raw string literals
# (R"(...)") that can't compile as C. Filter only that file from C sources and compile
# it as C++ separately. All other opengles sources stay as C.
ifeq ($(ENABLE_OPENGLES),yes)
    LVGL_OPENGLES_CXX_SRCS := $(filter $(LVGL_DIR)/src/drivers/opengles/assets/%,$(LVGL_SRCS))
    LVGL_SRCS := $(filter-out $(LVGL_DIR)/src/drivers/opengles/assets/%,$(LVGL_SRCS))
    LVGL_OBJS := $(patsubst $(LVGL_DIR)/%.c,$(OBJ_DIR)/lvgl/%.o,$(LVGL_SRCS))
    LVGL_OPENGLES_OBJS := $(patsubst $(LVGL_DIR)/%.c,$(OBJ_DIR)/lvgl/%.o,$(LVGL_OPENGLES_CXX_SRCS))
else
    LVGL_OPENGLES_OBJS :=
endif

# Helix XML engine (extracted from LVGL, with our patches baked in)
HELIX_XML_DIR := lib/helix-xml
HELIX_XML_SRCS := $(wildcard $(HELIX_XML_DIR)/src/xml/*.c $(HELIX_XML_DIR)/src/xml/parsers/*.c $(HELIX_XML_DIR)/src/libs/expat/*.c)
HELIX_XML_OBJS := $(patsubst $(HELIX_XML_DIR)/%.c,$(OBJ_DIR)/helix-xml/%.o,$(HELIX_XML_SRCS))

# lv_markdown (LVGL markdown widget)
LV_MARKDOWN_DIR := lib/lv_markdown
LV_MARKDOWN_INC := -isystem $(LV_MARKDOWN_DIR)/src -isystem $(LV_MARKDOWN_DIR)/deps/md4c
LV_MARKDOWN_SRCS := $(wildcard $(LV_MARKDOWN_DIR)/src/*.c) $(LV_MARKDOWN_DIR)/deps/md4c/md4c.c
LV_MARKDOWN_OBJS := $(patsubst $(LV_MARKDOWN_DIR)/%.c,$(OBJ_DIR)/lv_markdown/%.o,$(LV_MARKDOWN_SRCS))

# quirc (QR code decoder library)
QUIRC_DIR := lib/quirc
QUIRC_INC := -isystem $(QUIRC_DIR)/lib
QUIRC_SRCS := $(wildcard $(QUIRC_DIR)/lib/*.c)
QUIRC_OBJS := $(patsubst $(QUIRC_DIR)/%.c,$(OBJ_DIR)/quirc/%.o,$(QUIRC_SRCS))

# Monocypher (BLAKE2b + Ed25519 for release manifest signatures)
MONOCYPHER_DIR := lib/monocypher
MONOCYPHER_INC := -isystem $(MONOCYPHER_DIR)
MONOCYPHER_SRCS := $(wildcard $(MONOCYPHER_DIR)/*.c)
MONOCYPHER_OBJS := $(patsubst $(MONOCYPHER_DIR)/%.c,$(OBJ_DIR)/monocypher/%.o,$(MONOCYPHER_SRCS))

# ML-DSA-87 (mldsa-native) and SLH-DSA-SHAKE-128f (slhdsa-c): the post-quantum signatures on
# release manifests. Verify only; lib/mldsa-native/helix_mldsa_config.h sets ML-DSA's options.
MLDSA_DIR := lib/mldsa-native/mldsa
SLHDSA_DIR := lib/slhdsa-c
PQ_CFLAGS := -DMLD_CONFIG_FILE='"mldsa-native/helix_mldsa_config.h"' -isystem lib
PQ_SRCS := $(MLDSA_DIR)/mldsa_native.c \
           $(addprefix $(SLHDSA_DIR)/,slh_dsa.c slh_shake.c sha3_api.c sha3_f1600.c)
PQ_OBJS := $(addprefix $(OBJ_DIR)/pq/,$(notdir $(PQ_SRCS:.c=.o)))

# libyuv (YUV scale + convert): only the timelapse player's YUV converter uses it,
# and only the Android app and the unit tests build that (mk/tests.mk). The C
# row functions are enough for tests, so no SIMD files and no inline assembly.
LIBYUV_DIR := lib/libyuv
LIBYUV_INC := -isystem $(LIBYUV_DIR)/include
LIBYUV_SRCS := $(filter-out $(addprefix $(LIBYUV_DIR)/source/,%_neon.cc %_neon64.cc %_sve.cc %_sme.cc),$(wildcard $(LIBYUV_DIR)/source/*.cc))
LIBYUV_OBJS := $(patsubst $(LIBYUV_DIR)/%.cc,$(OBJ_DIR)/libyuv/%.o,$(LIBYUV_SRCS))
LIBYUV_COMPILE = $(CXX) $(SUBMODULE_CXXFLAGS) -DLIBYUV_DISABLE_ASM $(1) $(LIBYUV_INC)

# ThorVG sources (.cpp files for SVG support)
THORVG_SRCS := $(sort $(shell find $(LVGL_DIR)/src/libs/thorvg -name "*.cpp" 2>/dev/null))
THORVG_OBJS := $(patsubst $(LVGL_DIR)/%.cpp,$(OBJ_DIR)/lvgl/%.o,$(THORVG_SRCS))

# cpp-terminal (modern TUI library)
CPP_TERMINAL_DIR := lib/cpp-terminal
# Use -isystem to suppress warnings from third-party headers in strict mode
CPP_TERMINAL_INC := -isystem $(CPP_TERMINAL_DIR)
CPP_TERMINAL_SRCS := $(wildcard $(CPP_TERMINAL_DIR)/cpp-terminal/*.cpp) \
                     $(wildcard $(CPP_TERMINAL_DIR)/cpp-terminal/private/*.cpp)
CPP_TERMINAL_OBJS := $(patsubst $(CPP_TERMINAL_DIR)/%.cpp,$(OBJ_DIR)/cpp-terminal/%.o,$(CPP_TERMINAL_SRCS))

# lv_markdown (markdown viewer widget + md4c parser)
LV_MARKDOWN_DIR := lib/lv_markdown
LV_MARKDOWN_INC := -isystem $(LV_MARKDOWN_DIR)/src -isystem $(LV_MARKDOWN_DIR)/deps/md4c
LV_MARKDOWN_SRCS := $(wildcard $(LV_MARKDOWN_DIR)/src/*.c) $(LV_MARKDOWN_DIR)/deps/md4c/md4c.c
LV_MARKDOWN_OBJS := $(patsubst $(LV_MARKDOWN_DIR)/%.c,$(OBJ_DIR)/lv_markdown/%.o,$(LV_MARKDOWN_SRCS))

# 3D G-code Rendering default (must be set before APP_SRCS filtering below)
# EGL/GLES is only available on Linux — disable on macOS
ifeq ($(UNAME_S),Darwin)
    ENABLE_GLES_3D ?= no
else
    ENABLE_GLES_3D ?= yes
endif

# Screensaver default (enabled on desktop/Pi, disabled on constrained targets)
ENABLE_SCREENSAVER ?= yes

# Application C sources
APP_C_SRCS := $(wildcard $(SRC_DIR)/*.c)
APP_C_OBJS := $(patsubst $(SRC_DIR)/%.c,$(OBJ_DIR)/%.o,$(APP_C_SRCS))

# Application C++ sources (exclude test binaries, splash and watchdog binaries)
# Include all subdirectories: ui/, api/, rendering/, printer/, print/, system/, application/
APP_SRCS := $(filter-out $(SRC_DIR)/test_dynamic_cards.cpp $(SRC_DIR)/test_responsive_theme.cpp $(SRC_DIR)/test_gcode_geometry.cpp $(SRC_DIR)/test_gcode_analysis.cpp $(SRC_DIR)/test_sdf_reconstruction.cpp $(SRC_DIR)/test_sparse_grid.cpp $(SRC_DIR)/test_partial_extraction.cpp $(SRC_DIR)/test_render_comparison.cpp $(SRC_DIR)/test_network_tester.cpp $(SRC_DIR)/helix_splash.cpp $(SRC_DIR)/helix_watchdog.cpp $(SRC_DIR)/helix_verify_main.cpp,$(wildcard $(SRC_DIR)/*.cpp) $(wildcard $(SRC_DIR)/*/*.cpp) $(wildcard $(SRC_DIR)/*/*/*.cpp))
# Exclude src/tools/ — standalone build tools have their own rules in tools.mk
APP_SRCS := $(filter-out $(wildcard $(SRC_DIR)/tools/*.cpp),$(APP_SRCS))
# The YUV converter needs libyuv, which only Android's build and the tests link.
APP_SRCS := $(filter-out $(SRC_DIR)/print/timelapse_yuv.cpp,$(APP_SRCS))
# Exclude src/bluetooth/ — built as separate shared library (mk/bluetooth.mk)
APP_SRCS := $(filter-out $(wildcard $(SRC_DIR)/bluetooth/*.cpp),$(APP_SRCS))
# Exclude GLES renderer when not enabled
ifneq ($(ENABLE_GLES_3D),yes)
    APP_SRCS := $(filter-out $(wildcard $(SRC_DIR)/rendering/gcode_gles_renderer*.cpp),$(APP_SRCS))
endif
# Screensaver sources: every saver, the parts they share and the manager
SCREENSAVER_SRCS := $(wildcard $(SRC_DIR)/ui/screensaver/*.cpp)
# Targets whose lv_conf.h LV_COLOR_DEPTH is 16. The savers below static_assert 32 bpp, so a
# 16 bpp target missing here fails to compile rather than shipping them.
SCREENSAVER_16BPP_TARGETS := armv7 ad5m ad5m-br cc1 mips k1 ad5x k2 snapmaker-u1
# Every saver now draws at both depths, so a 16 bpp build compiles all of them. A saver that
# cannot would be listed here and marked SAVER_DEPTH_32 in SCREENSAVERS; the two must agree.
SCREENSAVER_32BPP_ONLY_SRCS :=
ifneq ($(ENABLE_SCREENSAVER),yes)
    APP_SRCS := $(filter-out $(SCREENSAVER_SRCS),$(APP_SRCS))
else ifneq ($(filter $(PLATFORM_TARGET),$(SCREENSAVER_16BPP_TARGETS)),)
    APP_SRCS := $(filter-out $(SCREENSAVER_32BPP_ONLY_SRCS),$(APP_SRCS))
endif
# Mock backends (the --test simulator). Dev/test scaffolding: ON for every developer
# build, OFF under HELIX_PACKAGING=1 so released binaries do not carry it. Targets
# in mk/cross.mk that set ENABLE_MOCKS := no keep it off for dev builds too.
ifeq ($(HELIX_PACKAGING),1)
    ENABLE_MOCKS ?= no
else
    ENABLE_MOCKS ?= yes
endif

# PWM sysfs buzzer backend — the AD5M probes it (armv7, ad5m-br); the generic SBC builds
# (pi, pi32, x86, yocto, native) and the unified MIPS build (mips, k1, ad5x)
# carry it for a sound.pwm_channel setting, a buzzer wired to any board's
# hardware PWM pin. With no channel named, those builds never select it.
#
# The backend's own runtime probe is just "does /sys/class/pwm/pwmchip0 exist",
# which is true on boards whose PWM controller drives something else entirely: a
# CC1 has 8 channels there, no beeper on any of them, and its backlight on the
# same controller. So the probe cannot be trusted to decide this — the platform
# must, or the user naming the channel. M300 (the PRINTER's beeper, over gcode) is deliberately NOT gated and
# keeps working everywhere. The stock MIPS boards expose no sysfs pwmchip (the
# FlashForge MIPS boards' piezo goes through jz_pwm below, the K1's card through
# the PCM pipe); a MIPS board whose kernel does, such as a custom AD5X image,
# reaches its buzzer through the named channel.
#
# Decided HERE, above APP_OBJS, and not down in the sound-flags section: APP_OBJS
# is computed from APP_SRCS a few lines below, so a filter-out placed after it is
# a silent no-op that still compiles and still links the backend.
ifneq (,$(filter armv7 ad5m cc1 ad5m-br mips k1 ad5x pi pi-fbdev pi-both pi32 pi32-fbdev pi32-both x86 x86-fbdev x86-both yocto native,$(PLATFORM_TARGET)))
    # Which board probes the buzzer without a named channel, exporting it first
    # because the stock AD5M kernel ships pwm6 unexported, is the board row's
    # sysfs_pwm_buzzer (src/platform/board_identity.cpp): the armv7 build carries
    # the backend for the AD5M, and the CC1 it also runs on never probes it.
    PWM_SOUND_CXXFLAGS := -DHELIX_HAS_PWM_SOUND
else
    APP_SRCS := $(filter-out $(SRC_DIR)/sound/pwm_sound_backend.cpp,$(APP_SRCS))
endif

# The FlashForge MIPS boards' piezo via the jz_pwm DMA engine, exec'd through fx-pwm - there is no
# sysfs pwmchip on the X2600, so the sysfs PWM backend above cannot drive it.
# Compiled into the unified MIPS build and probed at runtime (/dev/jz_pwm + the
# fx-pwm binary): the K1 carries /dev/jz_pwm but no fx-pwm, so the probe fails
# there and the ladder falls through; a host build that happens to carry the
# binary simply falls through too, and remote-UI installs keep the M300 path.
ifneq (,$(filter mips k1 ad5x,$(PLATFORM_TARGET)))
    JZ_PWM_CXXFLAGS := -DHELIX_HAS_JZ_PWM
else
    APP_SRCS := $(filter-out $(SRC_DIR)/sound/jz_pwm_sound_backend.cpp,$(APP_SRCS))
endif

# A board with an ALSA playback card and an `aplay` binary whose static musl
# HelixScreen binary cannot reach libasound (the K1 series): PCM is piped to a
# child player. Compiled into the unified MIPS build and probed at runtime after
# jz_pwm, so an AD5X keeps its piezo and a board with neither falls through.
ifneq (,$(filter mips k1 ad5x,$(PLATFORM_TARGET)))
    PCM_PIPE_CXXFLAGS := -DHELIX_HAS_PCM_PIPE
else
    APP_SRCS := $(filter-out $(SRC_DIR)/sound/pcm_pipe_sound_backend.cpp,$(APP_SRCS))
endif

ifneq ($(ENABLE_MOCKS),yes)
    APP_SRCS := $(filter-out $(wildcard $(SRC_DIR)/mock/*_mock*.cpp $(SRC_DIR)/network/*_mock*.cpp $(SRC_DIR)/platform/usb/*_mock*.cpp),$(APP_SRCS))
    APP_SRCS := $(filter-out $(wildcard $(SRC_DIR)/printer/ams_backend_mock*.cpp),$(APP_SRCS))
    APP_SRCS := $(filter-out $(SRC_DIR)/mock/moonraker_api_mock.cpp,$(APP_SRCS))
    APP_SRCS := $(filter-out $(SRC_DIR)/diagnostics/mock_performance_source.cpp,$(APP_SRCS))
endif

# Remote-control subsystem (helixctl server + socket/HTTP transport + the folded
# `ctl`/`repl` client).
#
# ON for every DEVELOPER build, native or cross. A device binary you cannot
# drive from your desk means walking to the printer for every check, and the
# cross targets are how test rigs get built. OFF only for the PRODUCTION
# packaging/release builds, so shipped devices neither build it nor pay the
# overhead — that is what HELIX_PACKAGING marks. mk/cross.mk sets it on the
# package-* targets; CI's release workflow passes it on the command line.
#
# Compiled in but left off is not a state worth having: the server only listens
# under --remote / HELIX_REMOTE_CONTROL=1, so `make deploy-*` reads the stamp
# mk/rules.mk writes beside the binary and flips the device switch to match.
#
# Override either way on the command line:
#   make PLATFORM_TARGET=pi ENABLE_REMOTE_CONTROL=no
ifeq ($(HELIX_PACKAGING),1)
    ENABLE_REMOTE_CONTROL ?= no
else
    ENABLE_REMOTE_CONTROL ?= yes
endif

ifeq ($(ENABLE_REMOTE_CONTROL),yes)
    # The helixctl client is folded into helix-screen (src/remote/remote_client.cpp,
    # reached via the `ctl`/`repl` subcommands); it needs linenoise for the REPL.
    REMOTE_LINENOISE_OBJ := $(OBJ_DIR)/linenoise.o
else
    REMOTE_LINENOISE_OBJ :=
    APP_SRCS := $(filter-out $(wildcard $(SRC_DIR)/remote/*.cpp),$(APP_SRCS))
endif

# Diagnostic-upload gate (prestonbrown/helixscreen#1410): whether this build may
# ship debug bundles / crash reports to crash.helixscreen.org, or serve the log
# ring over the `ctl log` RPC. Official packaging builds (HELIX_PACKAGING=1)
# upload — the installed fleet is the telemetry. Every other build — plain
# local make, fork cross-builds — defaults OFF; our own dev rigs are turned on
# at deploy time instead (sync-device-features stamps
# HELIX_DIAGNOSTIC_UPLOADS=1 in the device env), because nothing build-side can
# tell our rig build from a source-modified fork build. A dev build can also be
# opted in for a run with HELIX_DIAGNOSTIC_UPLOADS=1 in the environment.
#
# The define only flips the runtime DEFAULT of helix::diag::uploads_enabled()
# and the payload marker; it never compiles the pipes out, so the opt-in needs
# no rebuild.
ifeq ($(HELIX_PACKAGING),1)
    ENABLE_DIAGNOSTIC_UPLOADS ?= yes
else
    ENABLE_DIAGNOSTIC_UPLOADS ?= no
endif

# Developer-only showcase panel. Not reachable from the shipped navigation
# (no PanelId, no PanelFactory wiring) — it exists as a live testbed for
# icon-font coverage (glyphs_panel). Dev-only: default ON for the native dev build, OFF for
# release/cross builds. Force into a device dev image with:
#   make PLATFORM_TARGET=pi ENABLE_DEV_PANELS=yes
ifeq ($(PLATFORM_TARGET),native)
    ENABLE_DEV_PANELS ?= yes
else
    ENABLE_DEV_PANELS ?= no
endif

ifneq ($(ENABLE_DEV_PANELS),yes)
    APP_SRCS := $(filter-out $(SRC_DIR)/ui/debug/ui_panel_glyphs.cpp,$(APP_SRCS))
endif
APP_OBJS := $(patsubst $(SRC_DIR)/%.cpp,$(OBJ_DIR)/%.o,$(APP_SRCS))

# Linenoise (bundled line-editing library) for the folded REPL. Built as C99 with
# _GNU_SOURCE so strdup/fchmod/fileno are declared — without it they are implicit
# int, truncating strdup's 64-bit pointer to 32 bits (corrupt history -> SIGSEGV).
$(OBJ_DIR)/linenoise.o: lib/linenoise/linenoise.c
	$(Q)mkdir -p $(dir $@)
	$(ECHO) "$(BLUE)[CC]$(RESET) $<"
	$(Q)$(CC) -std=c99 -D_GNU_SOURCE -Wall -Os -c $< -o $@

# libhv dns_resolv.c — needed by safe_resolve.h on statically-linked ARM/MIPS
# targets (avoids glibc __check_pf SIGSEGV). Only compiled for cross builds.
# Uses APP_ prefix to avoid collision with DNS_RESOLV_OBJ in tests.mk.
ifneq ($(CROSS_COMPILE),)
    APP_DNS_RESOLV_OBJ := $(OBJ_DIR)/dns_resolv.o
else
    APP_DNS_RESOLV_OBJ :=
endif

# Objective-C++ sources (macOS only - .mm files)
# Only include on macOS, exclude on Linux to avoid linking errors
ifeq ($(UNAME_S),Darwin)
    OBJCPP_SRCS := $(wildcard $(SRC_DIR)/*.mm)
    OBJCPP_OBJS := $(patsubst $(SRC_DIR)/%.mm,$(OBJ_DIR)/%.o,$(OBJCPP_SRCS))
else
    OBJCPP_SRCS :=
    OBJCPP_OBJS :=
endif

# Font sources — assembled per-platform from mk/fonts.mk tier lists
# FONT_TIERS is set per-platform in mk/cross.mk (default: all)
FONT_SRCS := $(TIER_FONT_SRCS)
FONT_OBJS := $(patsubst %.c,$(OBJ_DIR)/%.o,$(FONT_SRCS))

# Material Design Icons - REMOVED
# Icons are now font-based using MDI font glyphs (mdi_icons_*.c)
# See include/ui_icon_codepoints.h for icon mapping

# SDL2 - Only needed for native desktop builds (not embedded targets)
# Cross-compilation targets use framebuffer/DRM instead
ifeq ($(ENABLE_SDL),yes)
    SDL2_SYSTEM_AVAILABLE := $(shell command -v sdl2-config 2>/dev/null)
    ifneq ($(SDL2_SYSTEM_AVAILABLE),)
        # System SDL2 found - use it
        SDL2_INC := $(shell sdl2-config --cflags)
        SDL2_LIBS := $(shell sdl2-config --libs)
        SDL2_LIB :=
    else
        # No system SDL2 - build from submodule. The build dir lives under
        # BUILD_DIR: lib/sdl2 is one checkout shared by every worktree, and the
        # desktop release and a native build configure SDL differently.
        SDL2_DIR := lib/sdl2
        SDL2_BUILD_DIR := $(BUILD_DIR)/sdl2
        SDL2_LIB := $(SDL2_BUILD_DIR)/libSDL2.a
        SDL2_INC := -I$(SDL2_DIR)/include -I$(SDL2_BUILD_DIR)/include -I$(SDL2_BUILD_DIR)/include-config-release
        SDL2_LIBS := $(SDL2_LIB)
        # A static libSDL2 leaves its own system dependencies to the final link;
        # glibc before 2.34 keeps shm_open and clock_* in librt.
        ifeq ($(UNAME_S),Linux)
            SDL2_LIBS += -lrt
        endif
    endif
else
    # Embedded target - no SDL2
    SDL2_INC :=
    SDL2_LIBS :=
    SDL2_LIB :=
endif

# libhv (WebSocket client for Moonraker) - Use system version if available, otherwise build from submodule
# LIBHV_DIR always points to the submodule — needed for internal headers (e.g. base/dns_resolv.h)
LIBHV_DIR := lib/libhv
# A sanitizer flavour links a libhv compiled with its own sanitizer, so TSan sees
# libhv's accesses and its atomics, and ASan its heap. LIBHV_SANITIZE_FLAGS holds
# that sanitizer's compile flags: test-asan/test-tsan pass them on the command
# line, and a native `make SANITIZE=...` takes SANITIZE_FLAGS. Each flavour gets
# its own archive and object dir (libhv-tsan.a, libhv-objs-tsan/), so the plain
# and instrumented builds in one tree never rebuild or overwrite each other's.
# Cross builds keep the one per-platform libhv their BUILD_DIR already isolates.
ifeq ($(CROSS_COMPILE),)
    LIBHV_SANITIZE_FLAGS ?= $(SANITIZE_FLAGS)
else
    LIBHV_SANITIZE_FLAGS :=
endif
# $(call libhv_flavour,<sanitizer flags>): the flavour's suffix, empty for plain.
libhv_flavour = $(if $(findstring -fsanitize=address,$(1)),-asan)$(if $(findstring -fsanitize=thread,$(1)),-tsan)
# $(call libhv_archive,<sanitizer flags>): the archive that flavour links.
libhv_archive = $(BUILD_DIR)/lib/libhv$(call libhv_flavour,$(1)).a
LIBHV_FLAVOUR := $(call libhv_flavour,$(LIBHV_SANITIZE_FLAGS))
LIBHV_ARCHIVE := $(call libhv_archive,$(LIBHV_SANITIZE_FLAGS))
LIBHV_PKG_CONFIG := $(shell pkg-config --exists libhv 2>/dev/null && echo "yes")
ifeq ($(YOCTO_BUILD),yes)
    # Yocto: libhv comes from DEPENDS (sysroot include/link paths baked into CC).
    # Submodule path supplies internal headers (base/dns_resolv.h, cpputil/ifconfig.h)
    # not shipped by the libhv public install.
    LIBHV_INC := -isystem $(LIBHV_DIR)/include -isystem $(LIBHV_DIR)/cpputil -isystem $(LIBHV_DIR)
    LIBHV_LIBS := -lhv
    LIBHV_LIB :=
else ifeq ($(LIBHV_PKG_CONFIG),yes)
    # System libhv found via pkg-config (pkg-config already returns system include paths)
    # Also add submodule path for internal headers used by tests
    LIBHV_INC := $(shell pkg-config --cflags libhv) -isystem $(LIBHV_DIR)
    LIBHV_LIBS := $(shell pkg-config --libs libhv)
    LIBHV_LIB :=
else
    # No system libhv - build from submodule to $(BUILD_DIR)/lib/ for architecture isolation
    # This allows concurrent native/pi/ad5m builds without conflicts
    # Use -isystem to suppress warnings from third-party headers in strict mode
    LIBHV_INC := -isystem $(LIBHV_DIR)/include -isystem $(LIBHV_DIR)/cpputil -isystem $(LIBHV_DIR)
    LIBHV_LIB := $(LIBHV_ARCHIVE)
    LIBHV_LIBS := $(LIBHV_LIB)
endif

# libhv's build generates the headers under include/hv/ (json.hpp among them). A
# libhv built into build/ keeps its archive across a checkout that lost the
# generated headers, so the header is tracked on its own: with a system or Yocto
# libhv there is nothing to rebuild and the variable stays empty.
ifneq ($(LIBHV_LIB),)
    LIBHV_JSON_HEADER := $(LIBHV_DIR)/include/hv/json.hpp
else
    LIBHV_JSON_HEADER :=
endif

# spdlog (logging library) - Use system version if available, otherwise use submodule
# Check for actual header file to avoid $(dir) path issues with directory paths
SPDLOG_HOST_HEADER_PATHS := /usr/include/spdlog/spdlog.h /usr/local/include/spdlog/spdlog.h /opt/homebrew/include/spdlog/spdlog.h
# The host's paths are probed only for a build that runs on this host (native)
# or whose compiler resolves them in its own sysroot (yocto). A cross build
# that found the build host's spdlog would compile against the host's headers,
# so every other platform target uses the bundled copy (#1979).
ifneq ($(filter native yocto,$(PLATFORM_TARGET)),)
    SPDLOG_SYSTEM_HEADER_PATHS := $(SPDLOG_HOST_HEADER_PATHS)
else
    SPDLOG_SYSTEM_HEADER_PATHS :=
endif
SPDLOG_SYSTEM_HEADER := $(firstword $(wildcard $(SPDLOG_SYSTEM_HEADER_PATHS)))
ifneq ($(SPDLOG_SYSTEM_HEADER),)
    # System spdlog found
    # /usr/include and /usr/local/include are in compiler defaults - no -isystem needed
    # /opt/homebrew/include is NOT in macOS compiler defaults - needs explicit -isystem
    ifeq ($(SPDLOG_SYSTEM_HEADER),/opt/homebrew/include/spdlog/spdlog.h)
        SPDLOG_INC := -isystem /opt/homebrew/include
    else
        # /usr/include or /usr/local/include - compiler already searches these
        SPDLOG_INC :=
    endif
else
    # No system spdlog - use submodule
    SPDLOG_DIR := lib/spdlog
    # A copy of spdlog's logger.h with patches/spdlog-shared-formatter.patch, found before the
    # original. lib/spdlog is one checkout for every worktree, so it is never patched in place.
    SPDLOG_OVERLAY := $(BUILD_DIR)/generated/spdlog-overlay
    SPDLOG_OVERLAY_H := $(SPDLOG_OVERLAY)/include/spdlog/logger.h
    # Use -isystem to suppress warnings from third-party headers in strict mode
    SPDLOG_INC := -isystem $(SPDLOG_OVERLAY)/include -isystem $(SPDLOG_DIR)/include
    # Compiled once from lib/spdlog/src and linked into every binary, instead of
    # header-only code instantiated in every translation unit. A system spdlog
    # above stays header-only.
    SPDLOG_DEFINES := -DSPDLOG_COMPILED_LIB
    SPDLOG_OBJS := $(patsubst $(SPDLOG_DIR)/src/%.cpp,$(OBJ_DIR)/spdlog/%.o,$(wildcard $(SPDLOG_DIR)/src/*.cpp))
endif

# fmt (formatting library required by header-only spdlog)
# For cross-compilation, we can't use host pkg-config - must detect target library directly
ifeq ($(YOCTO_BUILD),yes)
    # Yocto: libfmt from DEPENDS, sysroot-aware linker resolves -lfmt.
    FMT_LIBS := -lfmt
else ifneq ($(CROSS_COMPILE),)
    # Cross-compiling: check if target fmt library exists (installed via libfmt-dev:arm64 etc.)
    FMT_TARGET_LIB := $(shell ls /usr/lib/$(TARGET_TRIPLE)/libfmt.so 2>/dev/null || ls /usr/lib/$(TARGET_TRIPLE)/libfmt.a 2>/dev/null)
    ifneq ($(FMT_TARGET_LIB),)
        ifeq ($(PLATFORM_TARGET),pi)
            # Pi: skip external fmt — spdlog bundles its own, and linking against
            # system libfmt causes soname mismatches across Debian versions
            # (Bullseye ships libfmt.so.7, Bookworm ships libfmt.so.9)
            FMT_LIBS :=
        else
            FMT_LIBS := -lfmt
        endif
    else
        # No target fmt - build will fail if spdlog requires it
        FMT_LIBS :=
    endif
else
    # Native build: use pkg-config normally
    FMT_PKG_CONFIG := $(shell pkg-config --exists fmt 2>/dev/null && echo "yes")
    ifeq ($(FMT_PKG_CONFIG),yes)
        FMT_LIBS := $(shell pkg-config --libs fmt)
    else
        FMT_LIBS :=
    endif
endif

# libsystemd (for systemd journal logging on Linux)
# Only check on Linux (native or cross-compile), not macOS
SYSTEMD_LIBS :=
SYSTEMD_CXXFLAGS :=
ifneq ($(UNAME_S),Darwin)
    ifneq ($(CROSS_COMPILE),)
        # Cross-compiling: check if target libsystemd exists
        SYSTEMD_TARGET_LIB := $(shell ls /usr/lib/$(TARGET_TRIPLE)/libsystemd.so 2>/dev/null || ls /usr/lib/$(TARGET_TRIPLE)/libsystemd.a 2>/dev/null)
        ifneq ($(SYSTEMD_TARGET_LIB),)
            SYSTEMD_CXXFLAGS := -DHELIX_HAS_SYSTEMD
            SYSTEMD_LIBS := -lsystemd
        endif
    else ifneq ($(PLATFORM_TARGET),x86-desktop)
        # Native Linux build: use pkg-config. The released desktop build stays
        # off libsystemd: it runs as a window, not a service, and a desktop
        # distro without systemd would otherwise refuse to load the binary.
        SYSTEMD_PKG_CONFIG := $(shell pkg-config --exists libsystemd 2>/dev/null && echo "yes")
        ifeq ($(SYSTEMD_PKG_CONFIG),yes)
            SYSTEMD_CXXFLAGS := -DHELIX_HAS_SYSTEMD
            SYSTEMD_LIBS := $(shell pkg-config --libs libsystemd)
        endif
    endif
endif

# 3D G-code Rendering
# ENABLE_GLES_3D: GPU-accelerated OpenGL ES 2.0 via EGL (Pi + desktop Linux)
# (default set earlier, before APP_SRCS filtering)

ifeq ($(ENABLE_GLES_3D),yes)
    GLES3D_DEFINES := -DENABLE_GLES_3D
else
    GLES3D_DEFINES :=
endif

# Flying Toasters screensaver (desktop/Pi only)
ifeq ($(ENABLE_SCREENSAVER),yes)
    SCREENSAVER_DEFINES := -DHELIX_ENABLE_SCREENSAVER
else
    SCREENSAVER_DEFINES :=
endif

# Mock backend defines
ifeq ($(ENABLE_MOCKS),yes)
    MOCK_DEFINES := -DHELIX_ENABLE_MOCKS
else
    MOCK_DEFINES :=
endif

# Remote-control subsystem define (see ENABLE_REMOTE_CONTROL above)
ifeq ($(ENABLE_REMOTE_CONTROL),yes)
    REMOTE_CONTROL_DEFINES := -DHELIX_ENABLE_REMOTE_CONTROL
else
    REMOTE_CONTROL_DEFINES :=
endif

# Diagnostic-upload define (see ENABLE_DIAGNOSTIC_UPLOADS above): runtime
# default of helix::diag::uploads_enabled() plus the payload channel marker.
ifeq ($(ENABLE_DIAGNOSTIC_UPLOADS),yes)
    DIAG_UPLOAD_DEFINES := -DHELIX_ENABLE_DIAGNOSTIC_UPLOADS
else
    DIAG_UPLOAD_DEFINES :=
endif

# Developer-only showcase panels define (see ENABLE_DEV_PANELS above)
ifeq ($(ENABLE_DEV_PANELS),yes)
    DEV_PANELS_DEFINES := -DHELIX_ENABLE_DEV_PANELS
else
    DEV_PANELS_DEFINES :=
endif

# wpa_supplicant (WiFi control via wpa_ctrl interface)
WPA_DIR := lib/wpa_supplicant
# Output to $(BUILD_DIR)/lib/ for architecture isolation (native/pi/ad5m)
WPA_CLIENT_LIB := $(BUILD_DIR)/lib/libwpa_client.a
# Use -isystem to suppress warnings from third-party headers in strict mode
WPA_INC := -isystem $(WPA_DIR)/src/common -isystem $(WPA_DIR)/src/utils

# Force-included ahead of every app and test C++ source. It supplies LVGL,
# helix-xml and the common STL headers, and many sources compile only
# because of it. It is an ordinary header, tracked through each object's .d
# file; nothing is precompiled.
FORCED_INCLUDE := -include $(INC_DIR)/lvgl_pch.h

# Include paths
# Project includes use -I (warnings enabled), library includes use -isystem (warnings suppressed)
# This allows `make strict` to catch issues in project code while ignoring third-party header warnings
# stb_image headers (used for thumbnail processing)
STB_INC := -isystem lib/stb
INCLUDES := -I. -I$(INC_DIR) -Isrc/generated -I$(BUILD_DIR)/generated -isystem lib -isystem lib/glm $(LVGL_INC) $(LIBHV_INC) $(SPDLOG_INC) $(STB_INC) $(LV_MARKDOWN_INC) $(QUIRC_INC) $(MONOCYPHER_INC) $(LIBYUV_INC) -isystem lib/libvterm/include $(WPA_INC) $(SDL2_INC)

# The folded helixctl client (src/remote/remote_client.cpp) includes linenoise.h.
ifeq ($(ENABLE_REMOTE_CONTROL),yes)
    INCLUDES += -I lib/linenoise
endif

# Common linker flags (used by both macOS and Linux)
LDFLAGS_COMMON := $(SDL2_LIBS) $(LIBHV_LIBS) $(FMT_LIBS) -lz -lm -lpthread

# Platform-specific configuration
# Cross-compilation targets (pi, ad5m, k1) are Linux-based embedded systems
ifeq ($(YOCTO_BUILD),yes)
    # Yocto/bitbake: CC already carries sysroot + mcpu/mfpu flags. All dependencies
    # come from DEPENDS in the .bb recipe (libhv, openssl, spdlog, fmt, alsa-lib,
    # libusb1, wpa-supplicant, libnl). Do not build any submodule library here —
    # link against system libraries resolved by the sysroot-aware toolchain.
    NPROC := $(shell nproc 2>/dev/null || echo 4)
    LIBNL_LIBS := -lnl-genl-3 -lnl-3
    # Preserve bitbake's env LDFLAGS (--hash-style=gnu, -Wl,-z,relro, etc.) —
    # do not clobber. Prepending $(LDFLAGS) lets Yocto's security/packaging
    # flags flow through the final link.
    LDFLAGS := $(LDFLAGS) $(LIBHV_LIBS) $(FMT_LIBS) -lwpa_client $(LIBNL_LIBS) -ldl -lz -lm -lpthread
    ifeq ($(ENABLE_SSL),yes)
        LDFLAGS += -lssl -lcrypto
    endif
    LDFLAGS += $(TARGET_LDFLAGS)
    PLATFORM := Linux-yocto
    # No submodule wpa_client to depend on — wpa-supplicant recipe installs libwpa_client.
    WPA_DEPS :=
    WPA_CLIENT_LIB :=
else ifneq ($(CROSS_COMPILE)$(filter x86 x86-fbdev x86-both,$(PLATFORM_TARGET)),)
    # Platform builds (cross-compilation or x86 Docker native)
    NPROC := $(shell nproc 2>/dev/null || sysctl -n hw.ncpu 2>/dev/null || echo 4)
    # libnl libraries: cross-compiled targets use static archives from submodule,
    # x86 native uses system libnl via pkg-config
    ifneq (,$(filter x86 x86-fbdev x86-both,$(PLATFORM_TARGET)))
        LIBNL_LIBS := -lnl-genl-3 -lnl-3
    else
        LIBNL_LIBS := $(BUILD_DIR)/lib/libnl-genl-3.a $(BUILD_DIR)/lib/libnl-3.a
    endif
    # Embedded targets link against libhv and wpa_supplicant
    # No SDL2 - display handled by framebuffer/DRM
    # SSL is optional - only needed if connecting to remote Moonraker over HTTPS
    # Note: libnl must come AFTER wpa_client (static linking order matters)
    # Note: -L path only for targets that link against host libs (Pi, AD5M);
    # the toolchains below each carry their own sysroot
    ifneq ($(filter mips k1 ad5x,$(PLATFORM_TARGET)),)
        # No system library path: these toolchains are self-contained.
        # The unified MIPS build (mips/k1/ad5x) uses the ct-ng musl toolchain
        # and links fully static, so nothing resolves from a host or chroot at runtime.
        LDFLAGS := $(LIBHV_LIBS) $(FMT_LIBS) $(WPA_CLIENT_LIB) $(LIBNL_LIBS) -ldl -lz -lm -lpthread
    else ifeq ($(PLATFORM_TARGET),k2)
        # K2 uses musl - fully static, no system library paths needed (same as K1)
        LDFLAGS := $(LIBHV_LIBS) $(FMT_LIBS) $(WPA_CLIENT_LIB) $(LIBNL_LIBS) -ldl -lz -lm -lpthread
    else ifeq ($(PLATFORM_TARGET),ad5m-br)
        # A Buildroot toolchain links against its own sysroot; a host -L path is
        # refused by its compiler wrapper.
        LDFLAGS := $(LIBHV_LIBS) $(FMT_LIBS) $(WPA_CLIENT_LIB) $(LIBNL_LIBS) -ldl -lz -lm -lpthread
    else
        LDFLAGS := -L/usr/lib/$(TARGET_TRIPLE) $(LIBHV_LIBS) $(FMT_LIBS) $(WPA_CLIENT_LIB) $(LIBNL_LIBS) $(SYSTEMD_LIBS) -ldl -lz -lm -lpthread
        # libusb only available on Pi/x86 targets (ad5m/cc1 use standalone ARM toolchains without it)
        ifneq (,$(filter pi pi-fbdev pi-both pi32 pi32-fbdev pi32-both x86 x86-fbdev x86-both,$(PLATFORM_TARGET)))
            LDFLAGS += -lusb-1.0
            CXXFLAGS += -isystem /usr/include/libusb-1.0 -DHELIX_HAS_LIBUSB=1
        endif
    endif
    ifeq ($(ENABLE_SSL),yes)
        ifneq (,$(filter pi pi-fbdev pi-both pi32 pi32-fbdev pi32-both x86 x86-fbdev x86-both,$(PLATFORM_TARGET)))
            # Static-link OpenSSL to avoid soname mismatch across OS versions
            # Pi: Bullseye has libssl.so.1.1, Bookworm has libssl.so.3
            LDFLAGS += -Wl,-Bstatic -lssl -lcrypto -Wl,-Bdynamic
        else
            LDFLAGS += -lssl -lcrypto
        endif
    endif
    # 32-bit MIPS has no 64-bit atomic instructions: std::atomic<int64_t> and OpenSSL's
    # reference counts and counters call libatomic, a static archive that has to follow
    # everything using it.
    ifneq ($(filter mips k1 ad5x,$(PLATFORM_TARGET)),)
        LDFLAGS += -latomic
    endif
    # Add target-specific linker flags (e.g., -lstdc++fs for GCC 8)
    LDFLAGS += $(TARGET_LDFLAGS)
    # DRM backend requires libdrm for display; libinput for LVGL input drivers.
    # A DLOPEN_GPU_LIBS build loads all of them at runtime instead (mk/implib.mk).
    ifeq ($(DISPLAY_BACKEND)-$(DLOPEN_GPU_LIBS),drm-)
        LDFLAGS += -ldrm
        ifneq ($(SNAPMAKER_SKIP_LIBINPUT),yes)
            LDFLAGS += -linput
        endif
        # EGL/GLES/GBM for the 3D G-code renderer (src/rendering/gcode_gles_renderer.cpp)
        # and any LVGL EGL display path once one is compiled.
        ifneq ($(filter yes,$(ENABLE_OPENGLES) $(ENABLE_GLES_3D)),)
            LDFLAGS += -lEGL -lGLESv2 -lgbm
        endif
    endif
    PLATFORM := Linux-$(TARGET_ARCH)
    WPA_DEPS := $(WPA_CLIENT_LIB)
    # Strip embedded binaries for size (CI extracts symbols first, then strips)
    ifeq ($(STRIP_BINARY),yes)
        STRIP_CMD := $(CROSS_COMPILE)strip
        NM_CMD := $(CROSS_COMPILE)nm
    endif
else ifeq ($(UNAME_S),Darwin)
    # macOS native build - Uses CoreWLAN framework for WiFi (with fallback to mock)
    NPROC := $(shell sysctl -n hw.ncpu 2>/dev/null || echo 4)

    # Set minimum macOS version (10.15 Catalina for CoreWLAN/CoreLocation modern APIs)
    MACOS_MIN_VERSION := 10.15
    MACOS_DEPLOYMENT_TARGET := -mmacosx-version-min=$(MACOS_MIN_VERSION)

    CFLAGS += $(MACOS_DEPLOYMENT_TARGET)
    CXXFLAGS += $(MACOS_DEPLOYMENT_TARGET)
    # macOS has no gettid() — override libhv's hconfig.h which incorrectly assumes it
    CFLAGS += -DHAVE_GETTID=0
    CXXFLAGS += -DHAVE_GETTID=0
    SUBMODULE_CFLAGS += $(MACOS_DEPLOYMENT_TARGET)
    SUBMODULE_CXXFLAGS += $(MACOS_DEPLOYMENT_TARGET)
    # libusb detection via pkg-config (Homebrew paths aren't in default search path)
    LIBUSB_CFLAGS := $(shell pkg-config --cflags libusb-1.0 2>/dev/null)
    LIBUSB_LIBS := $(shell pkg-config --libs libusb-1.0 2>/dev/null)
    ifneq ($(LIBUSB_LIBS),)
        CFLAGS += $(LIBUSB_CFLAGS)
        CXXFLAGS += $(LIBUSB_CFLAGS) -DHELIX_HAS_LIBUSB=1
    endif
    # -Wl,-w suppresses linker warnings about macOS version mismatches between
    # our 10.15 deployment target and libraries built for newer versions
    LDFLAGS := -Wl,-w $(LDFLAGS_COMMON) -framework Foundation -framework CoreFoundation -framework Security -framework CoreWLAN -framework CoreLocation -framework Cocoa -framework IOKit -framework CoreVideo -framework AudioToolbox -framework ForceFeedback -framework Carbon -framework CoreAudio -framework Metal -liconv $(LIBUSB_LIBS)
    PLATFORM := macOS
    WPA_DEPS :=
else
    # Linux native build - Include libwpa_client.a for WiFi control
    NPROC := $(shell nproc 2>/dev/null || echo 4)
    # Note: -lstdc++fs needed for std::experimental::filesystem on GCC < 9
    ifeq ($(PLATFORM_TARGET),x86-desktop)
        # Static OpenSSL, as for x86: Bullseye ships libssl.so.1.1, newer
        # distros libssl.so.3.
        LINUX_SSL_LIBS := -Wl,-Bstatic -lssl -lcrypto -Wl,-Bdynamic
        # A release binary: extract symbols, then strip, like every cross target.
        STRIP_CMD := strip
        NM_CMD := nm
    else
        LINUX_SSL_LIBS := -lssl -lcrypto
    endif
    LDFLAGS := $(LDFLAGS_COMMON) $(WPA_CLIENT_LIB) $(SYSTEMD_LIBS) -lusb-1.0 $(LINUX_SSL_LIBS) -ldl -lstdc++fs
    CXXFLAGS += -isystem /usr/include/libusb-1.0 -DHELIX_HAS_LIBUSB=1
    # The 3D G-code renderer gets GLES2 from the context SDL creates
    # (gles2_loader.h), so no -lGLESv2: a desktop without it still starts.
    PLATFORM := Linux
    WPA_DEPS := $(WPA_CLIENT_LIB)
endif

# Add 3D renderer defines to compiler flags
CFLAGS += $(GLES3D_DEFINES)
CXXFLAGS += $(GLES3D_DEFINES)

# Add screensaver defines to compiler flags
CFLAGS += $(SCREENSAVER_DEFINES)
CXXFLAGS += $(SCREENSAVER_DEFINES)

# Add mock defines to compiler flags
CFLAGS += $(MOCK_DEFINES)
CXXFLAGS += $(MOCK_DEFINES)

CXXFLAGS += $(SPDLOG_DEFINES)

# Add remote-control defines to compiler flags
CFLAGS += $(REMOTE_CONTROL_DEFINES)
CXXFLAGS += $(REMOTE_CONTROL_DEFINES)

# Add diagnostic-upload defines to compiler flags
CFLAGS += $(DIAG_UPLOAD_DEFINES)
CXXFLAGS += $(DIAG_UPLOAD_DEFINES)

# Add developer-panel defines to compiler flags
CFLAGS += $(DEV_PANELS_DEFINES)
CXXFLAGS += $(DEV_PANELS_DEFINES)

# Add systemd defines to C++ compiler flags (for logging_init.cpp)
CXXFLAGS += $(SYSTEMD_CXXFLAGS)

# ALSA audio backend — real waveform synthesis on Linux targets with libasound2
# Enabled for: Pi (all variants), x86 SBCs, Snapmaker U1 (no built-in card; a USB one)
# Not available on: macOS (no ALSA), AD5M (no sound card), K1/K2/MIPS (musl, no ALSA;
# the K1's card is reached through the PCM pipe backend above instead)
ALSA_LIBS :=
ALSA_CXXFLAGS :=
ifneq (,$(filter pi pi-fbdev pi-both pi32 pi32-fbdev pi32-both x86 x86-fbdev x86-both snapmaker-u1,$(PLATFORM_TARGET)))
    ALSA_CXXFLAGS := -DHELIX_HAS_ALSA
    ALSA_LIBS := -lasound
else ifeq ($(PLATFORM_TARGET),native)
    ifeq ($(UNAME_S),Linux)
        ALSA_PKG := $(shell pkg-config --exists alsa 2>/dev/null && echo "yes")
        ifeq ($(ALSA_PKG),yes)
            ALSA_CXXFLAGS := -DHELIX_HAS_ALSA $(shell pkg-config --cflags alsa 2>/dev/null)
            ALSA_LIBS := $(shell pkg-config --libs alsa 2>/dev/null)
        endif
    endif
endif
CXXFLAGS += $(ALSA_CXXFLAGS)
LDFLAGS += $(ALSA_LIBS)

# Re-apply AddressSanitizer linker flags AFTER the per-platform LDFLAGS
# composition above (lines 580-694) — those use `LDFLAGS :=` which clobbers
# anything cross.mk's SANITIZE block injected. Must come last so platform
# library lists are present alongside ASAN runtime.
ifeq ($(SANITIZE),address)
    LDFLAGS += $(SANITIZE_FLAGS)
    ifneq ($(CROSS_COMPILE),)
        LDFLAGS += -static-libasan
    endif
endif

# Same re-application for TSAN, and for the same reason: the per-platform
# `LDFLAGS :=` above clobbers anything injected earlier.
ifeq ($(SANITIZE),thread)
    LDFLAGS += $(SANITIZE_FLAGS)
    ifneq ($(CROSS_COMPILE),)
        LDFLAGS += -static-libtsan
    endif
endif

# Line coverage, for `make cov-diff` -- which changed lines does the suite
# actually execute? Deliberately applied to CFLAGS/CXXFLAGS only and NOT to
# SUBMODULE_CFLAGS/SUBMODULE_CXXFLAGS: instrumenting LVGL, libhv and helix-xml
# would multiply build time and disk for lines no diff of ours ever touches.
# -fprofile-abs-path puts absolute source paths in the .gcno, so gcov resolves
# them no matter which directory the report is generated from. Compilers that
# reject it (clang before 15, the test host image's clang 14) get --coverage
# alone and report from the tree root.
#
# Appended here, after the per-platform `LDFLAGS :=` composition above, for the
# same reason the sanitizer flags are.
ifeq ($(COVERAGE),1)
    COVERAGE_FLAGS := --coverage $(shell $(CXX) -fprofile-abs-path -x c++ -fsyntax-only /dev/null >/dev/null 2>&1 && echo -fprofile-abs-path)
    CFLAGS += $(COVERAGE_FLAGS)
    CXXFLAGS += $(COVERAGE_FLAGS)
    LDFLAGS += --coverage
endif

# Per-case coverage, for scripts/test_covmap.py -- which app code each test case
# reaches. Clang only. The allowlist limits the counters to src/, and
# tests/unit/test_covmap_listener.cpp reads them between cases.
ifeq ($(COVMAP),1)
    CXXFLAGS += -DHELIX_COVMAP=1 -fsanitize-coverage=inline-8bit-counters,pc-table \
        -fsanitize-coverage-allowlist=$(CURDIR)/scripts/covmap_allowlist.txt
endif
# The switchable breaks of scripts/mutant_switches.py, in a tree it rewrote. The
# same listener records which of them each case reaches.
ifeq ($(MUTANTS),1)
    CXXFLAGS += -DHELIX_COVMAP=1 -DHELIX_MUTANTS=1 -include $(CURDIR)/tests/mutant_switch.h -w
endif

# Fast linker for host builds. helix-tests links 18 GB of objects into a 5 GB
# binary -- 99% of both is DWARF from `-O2 -g` -- and every mutation-gate hunk,
# every `make test`, pays that link again. Measured on this tree, same objects,
# same warm page cache: GNU ld 31s, lld 6s (cold cache: 73s vs 9s). Back to back
# on a contended box, one test TU plus the link: lld 46s, mold 18s.
#
# Host only. Cross toolchains ship their own ld and are not all lld-capable, and
# Yocto's LDFLAGS come from the recipe -- neither is ours to second-guess. macOS
# already defaults to ld64, which does not have this problem.
#
# FAST_LINK=0 opts out (bisecting a link-order bug, or comparing against ld).
FAST_LINK ?= 1
ifeq ($(FAST_LINK),1)
ifeq ($(CROSS_COMPILE),)
ifneq ($(YOCTO_BUILD),yes)
ifneq ($(UNAME_S),Darwin)
    # mold first, then lld. Both beat GNU ld by a wide margin on this link, and
    # every test build pays for it, so take the fastest one installed.
    #
    # Which one is usable is decided by scripts/pick-fast-linker.sh, not here:
    # scripts/check-deps.sh has to give a developer the same answer, and a rule
    # written out twice is a rule that drifts. It prints the name for -fuse-ld=
    # and explains an unusable linker on stderr. Empty means GNU ld, which is
    # correct everywhere and only slower.
    HOST_FAST_LD := $(strip $(shell $(CURDIR)/scripts/pick-fast-linker.sh '$(CXX)'))
    ifneq ($(HOST_FAST_LD),)
        LDFLAGS += -fuse-ld=$(HOST_FAST_LD)
    endif
endif
endif
endif
endif

# Sound system — synth, sequencer, backends (PWM/M300/SDL/ALSA), themes
# Tracker player — MOD/MED file playback with PCM samples (requires HELIX_HAS_SOUND)
#
# HELIX_HAS_SOUND:   Pi, x86, x86-desktop, armv7 (AD5M + CC1), ad5m-br, unified MIPS, native —
#                    any platform with audio output
# HELIX_HAS_TRACKER: Pi, x86, x86-desktop, native, unified MIPS — platforms
#                    cleared for tracker playback
# armv7/ad5m-br: tone-only on the AD5M. The PWM backend answers supports_render_source() false —
#   the piezo demodulates a duty-modulated carrier as static — so tracker playback
#   falls back to the set_voice note path on the sequencer thread: SCHED_OTHER, a
#   2 ms tick, and no print-state gating anywhere in the sound path. That is the
#   shape that starves the CPU running a print, so tracker stays off here until the
#   note fallback is measured against a running print on the hardware.
# ad5x: tracker on. The jz_pwm backend drives the tracker's PC-speaker path with
#   per-note buffers, so no PCM render loop is involved.
# K1, MIPS and AD5X: tone SFX via the jz_pwm backend, or PCM SFX through the PCM pipe
#   backend where the board has a card; on that backend the tracker renders PCM on
#   its render thread, unmeasured against a running print (HELIX_HAS_SOUND).
# K2, snapmaker-u1 and yocto match no branch below: no sound flags at all.
SOUND_CXXFLAGS :=
TRACKER_CXXFLAGS :=
ifneq (,$(filter pi pi-fbdev pi-both pi32 pi32-fbdev pi32-both x86 x86-fbdev x86-both,$(PLATFORM_TARGET)))
    SOUND_CXXFLAGS := -DHELIX_HAS_SOUND
    TRACKER_CXXFLAGS := -DHELIX_HAS_TRACKER
else ifneq (,$(filter armv7 ad5m cc1 ad5m-br mips k1 ad5x,$(PLATFORM_TARGET)))
    # armv7/ad5m-br: the AD5M's PWM buzzer for tone-mode SFX only; tracker
    # playback is withheld. The CC1 finds no backend and plays nothing.
    SOUND_CXXFLAGS := -DHELIX_HAS_SOUND
    ifneq (,$(filter mips k1 ad5x,$(PLATFORM_TARGET)))
        # Unified MIPS: the jz_pwm backend drives the tracker's PC-speaker
        # (synth fallback) path — per-note buffers, no PCM render loop involved.
        # The PCM pipe backend does run one.
        TRACKER_CXXFLAGS := -DHELIX_HAS_TRACKER
    endif
else ifneq (,$(filter native x86-desktop,$(PLATFORM_TARGET)))
    SOUND_CXXFLAGS := -DHELIX_HAS_SOUND
    TRACKER_CXXFLAGS := -DHELIX_HAS_TRACKER
endif
CXXFLAGS +=$(SOUND_CXXFLAGS) $(TRACKER_CXXFLAGS) $(PWM_SOUND_CXXFLAGS) $(JZ_PWM_CXXFLAGS) $(PCM_PIPE_CXXFLAGS)

# Feature gates. include/helix_features.h holds every gate's default; each one becomes a
# make variable here so mk/cross.mk can turn it off for a platform and make logic (the
# Lua objects below) can read it, and every gate is passed to the compiler explicitly.
HELIX_FEATURE_DEFAULTS := $(shell sed -n 's/^\#define \(HELIX_HAS_[A-Z0-9_]*\) \([0-9]*\)$$/\1=\2/p' $(INC_DIR)/helix_features.h)
ifeq ($(strip $(HELIX_FEATURE_DEFAULTS)),)
$(error no feature gate defaults read from $(INC_DIR)/helix_features.h)
endif
HELIX_FEATURE_GATES := $(foreach d,$(HELIX_FEATURE_DEFAULTS),$(firstword $(subst =, ,$(d))))
$(foreach d,$(HELIX_FEATURE_DEFAULTS),$(eval $(firstword $(subst =, ,$(d))) ?= $(lastword $(subst =, ,$(d)))))
# Lua 5.4 for the plugin runtime. Compiled as C++ so a Lua error is an exception and a
# binding's destructors run. The io, os, package and debug libraries stay out of the
# binary, which keeps them out of every plugin's reach.
LUA_DIR := lib/lua
ifeq ($(HELIX_HAS_PLUGINS),1)
LUA_EXCLUDED := lua.c onelua.c ltests.c linit.c liolib.c loslib.c loadlib.c ldblib.c
LUA_SRCS := $(filter-out $(addprefix $(LUA_DIR)/,$(LUA_EXCLUDED)),$(wildcard $(LUA_DIR)/*.c))
LUA_OBJS := $(patsubst $(LUA_DIR)/%.c,$(OBJ_DIR)/lua/%.o,$(LUA_SRCS))
else
LUA_OBJS :=
endif
# libvterm (vendored, MIT) parses the Host Terminal's output into a screen grid.
VTERM_DIR := lib/libvterm
ifeq ($(HELIX_HAS_HOST_TERMINAL),1)
VTERM_SRCS := $(wildcard $(VTERM_DIR)/src/*.c)
VTERM_OBJS := $(patsubst $(VTERM_DIR)/%.c,$(OBJ_DIR)/libvterm/%.o,$(VTERM_SRCS))
else
VTERM_OBJS :=
endif
# Lowest raw backlight level the panel renders visibly, as a percent of the raw
# range. Nonzero percent scales across [floor, max] so the dimmest slider level
# is the darkest visible level instead of black. settings.json's
# /display/backlight_floor_percent overrides it per panel.
HELIX_BACKLIGHT_FLOOR_PERCENT ?= 0
CXXFLAGS += $(foreach g,$(HELIX_FEATURE_GATES),-D$(g)=$($(g))) \
            -DHELIX_BACKLIGHT_FLOOR_PERCENT=$(HELIX_BACKLIGHT_FLOOR_PERCENT)

# Parallel build control
# A make that picks its own -j (plain `make`, or unlimited `make -j`) takes
# JOBS from `scripts/helix-claim jobs`: the jobpool's size when one is live,
# else the cores capped by memory. A make under the jobpool shim already
# carries the pool's jobserver and never reads JOBS. An explicit -jN passes
# through unchanged. The two-phase re-invoke that applies it lives in
# mk/rules.mk `all:` and mk/tests.mk `$(TEST_BIN)`.
#
# MAKEFLAGS format:
#   - 'make' or 'make -j': No 'jobserver' in MAKEFLAGS
#   - 'make -jN': MAKEFLAGS contains '--jobserver-fds=X,Y' or '--jobserver-auth'
#
# The shell text that asks helix-claim. Its answer is used only when it is one
# positive integer, anything else (no answer, an error, a second line) falls
# back to the cores, because make reads every extra word after -jN as a goal.
JOBS_QUERY = j=$$(scripts/helix-claim jobs 2>/dev/null) && [ "$$j" -gt 0 ] 2>/dev/null && echo $$j || echo $(NPROC)

# Asked once, and only when read, so a make under a bounded -jN never pays for it.
JOBS_CLAIMED = $(eval JOBS_CLAIMED := $(shell $(JOBS_QUERY)))$(JOBS_CLAIMED)
JOBS ?= $(JOBS_CLAIMED)

# The same answer as shell text, for the re-invoke recipes. make expands a
# recipe's whole logical line before the shell picks a branch, so $(JOBS) there
# would ask helix-claim even when MAKEFLAGS already carries a jobserver. A JOBS
# the caller set is used as given.
JOBS_SH = $(if $(filter file,$(origin JOBS)),$$($(JOBS_QUERY)),$(JOBS))

# Output synchronization for parallel builds (requires make 4.0+, ignored on 3.81).
# Only a JOBS=1 the caller set means serial; reading the default here would ask
# helix-claim on every parse.
ifneq ($(if $(filter file,$(origin JOBS)),default,$(JOBS)),1)
    MAKEFLAGS += --output-sync=target
endif

# Builds run niced, so the compositor and editor stay responsive while every
# core is busy. The desktop's own scheduler (system76-scheduler on thelio)
# drops a make to nice 19 only when it happens to notice it, and never lists
# helix-tests, so without this a sweep's shards can run at nice 0. Nested makes
# inherit it and see no need to go lower. HELIX_NICE=0 opts out.
HELIX_NICE ?= 10
ifneq ($(HELIX_NICE),0)
    # `nice` with no command prints its priority on GNU coreutils but only a
    # usage error on macOS, so its stderr stays inside the substitution.
    $(shell [ "$$(nice 2>/dev/null)" -lt $(HELIX_NICE) ] 2>/dev/null && renice -n $(HELIX_NICE) -p $$PPID >/dev/null 2>&1)
endif

# Binaries
TARGET := $(BIN_DIR)/helix-screen
MOONRAKER_INSPECTOR := $(BIN_DIR)/moonraker-inspector

# Test configuration
TEST_DIR := tests
TEST_UNIT_DIR := $(TEST_DIR)/unit
TEST_MOCK_DIR := $(TEST_DIR)/mocks
TEST_BIN := $(BIN_DIR)/helix-tests

# Unit tests (use real LVGL)
# Include tests from unit/ directory and unit/application/ subdirectory
TEST_SRCS := $(wildcard $(TEST_UNIT_DIR)/*.cpp)
TEST_APP_SRCS := $(wildcard $(TEST_UNIT_DIR)/application/*.cpp)
TEST_OBJS := $(patsubst $(TEST_UNIT_DIR)/%.cpp,$(OBJ_DIR)/tests/%.o,$(TEST_SRCS))
TEST_APP_OBJS_EXTRA := $(patsubst $(TEST_UNIT_DIR)/application/%.cpp,$(OBJ_DIR)/tests/application/%.o,$(TEST_APP_SRCS))

TEST_MAIN_OBJ := $(OBJ_DIR)/tests/test_main.o
CATCH2_OBJ := $(OBJ_DIR)/tests/catch_amalgamated.o
UI_TEST_UTILS_OBJ := $(OBJ_DIR)/tests/ui_test_utils.o
LVGL_TEST_FIXTURE_OBJ := $(OBJ_DIR)/tests/lvgl_test_fixture.o
HELIX_TEST_FIXTURE_OBJ := $(OBJ_DIR)/tests/helix_test_fixture.o
TEST_FIXTURES_OBJ := $(OBJ_DIR)/tests/test_fixtures.o
LVGL_UI_TEST_FIXTURE_OBJ := $(OBJ_DIR)/tests/lvgl_ui_test_fixture.o

# Mock objects for integration testing
MOCK_SRCS := $(wildcard $(TEST_MOCK_DIR)/*.cpp)
MOCK_OBJS := $(patsubst $(TEST_MOCK_DIR)/%.cpp,$(OBJ_DIR)/tests/mocks/%.o,$(MOCK_SRCS))

# Default target
.DEFAULT_GOAL := all

.PHONY: all build clean run test tests compile_commands compile_commands_full libhv-build apply-patches generate-fonts validate-fonts regen-fonts regen-text-fonts check-doc-anchors docs-pinned regen-lvgl-event-codes check-lvgl-event-codes update-mdi-cache help check-deps install-deps venv-setup icon format format-staged screenshots tools moonraker-inspector strict quality setup translations symbols strip dev install regen-filaments

# Fast development build: -O0 skips optimization passes (~2x faster compilation)
# Library code still builds at -O2 (via SUBMODULE_CFLAGS) since it rarely changes
dev:
	$(Q)$(MAKE) OPT=0 -j

# Developer setup - configure git hooks and commit template
setup:
	@git config core.hooksPath .githooks
	@git config commit.template .githooks/commit-template
	@$(HELIX_GIT_MERGE_DRIVER)
	@echo "✓ Git configured:"
	@echo "  - Pre-commit hook enabled (.githooks/)"
	@echo "  - Commit template enabled (.githooks/commit-template)"

# Help target - shows common commands, references topic-specific help
help:
	@if [ -t 1 ] && [ -n "$(TERM)" ] && [ "$(TERM)" != "dumb" ]; then \
		B='$(BOLD)'; R='$(RED)'; G='$(GREEN)'; Y='$(YELLOW)'; BL='$(BLUE)'; M='$(MAGENTA)'; C='$(CYAN)'; X='$(RESET)'; D='$(shell printf "\033[2m")'; \
	else \
		B=''; R=''; G=''; Y=''; BL=''; M=''; C=''; X=''; D=''; \
	fi; \
	echo "$${B}HelixScreen Build System$${X}"; \
	echo ""; \
	echo "$${C}Quick Start:$${X}"; \
	echo "  $${G}make setup$${X}        - Configure git hooks and commit template"; \
	echo "  $${G}make -j$${X}           - Build (parallel, auto-detects cores)"; \
	echo "  $${G}make dev$${X}          - Fast build (-O0, ~2x faster compilation)"; \
	echo "  $${G}make run$${X}          - Build and run the UI"; \
	echo "  $${G}make t F=[tag]$${X}    - Build, then run ONE tag or case (the inner loop)"; \
	echo "  $${G}make test$${X}         - Build unit tests (does not run them)"; \
	echo "  $${G}make clean$${X}        - Remove build artifacts"; \
	echo "  $${G}make strict$${X}       - Build with -Werror (warnings = errors)"; \
	echo ""; \
	echo "$${C}Common Tasks:$${X}"; \
	echo "  $${G}check-deps$${X}        - Verify dependencies are installed"; \
	echo "  $${G}install-deps$${X}      - Auto-install missing dependencies"; \
	echo "  $${G}format$${X}            - Auto-format C/C++ and XML files"; \
	echo "  $${G}compile_commands$${X}  - Generate compile_commands.json for IDE"; \
	echo ""; \
	echo "$${C}Tools:$${X}"; \
	echo "  $${G}tools$${X}             - Build diagnostic tools"; \
	echo "  $${G}moonraker-inspector$${X} - Query Moonraker printer metadata"; \
	echo "  $${G}validate-fonts$${X}    - Check all icons are in compiled fonts"; \
	echo "  $${G}regen-fonts$${X}       - Regenerate MDI icon fonts"; \
	echo "  $${G}regen-text-fonts$${X}  - Regenerate Noto Sans text/CJK fonts"; \
	echo "  $${G}docs-pinned$${X}       - Render docs with real citation line numbers into build/"; \
	echo "  $${G}regen-lvgl-event-codes$${X} - Mirror lv_event_code_t into the crash worker"; \
	echo "  $${G}quality$${X}           - Run all quality checks"; \
	echo "  $${G}icon$${X}              - Generate app icon from logo"; \
	echo ""; \
	echo "$${C}More Help:$${X}  $${D}(use these for detailed target lists)$${X}"; \
	echo "  $${Y}make help-build$${X}   - Build system, dependencies, patches"; \
	echo "  $${Y}make help-test$${X}    - All test targets and options"; \
	echo "  $${Y}make help-cross$${X}   - Cross-compilation and Pi deployment"; \
	echo "  $${Y}make help-all$${X}     - Show everything"; \
	echo ""; \
	echo "$${C}Platform:$${X} $(PLATFORM) $${D}($(NPROC) cores)$${X}"

# Show all help topics combined
.PHONY: help-all
help-all: help-build help-test help-cross help-remote
	@echo ""
	@if [ -t 1 ] && [ -n "$(TERM)" ] && [ "$(TERM)" != "dumb" ]; then \
		echo "$(CYAN)Material Icons:$(RESET)"; \
	else \
		echo "Material Icons:"; \
	fi
	@echo "  material-icons-list    - List registered icons"
	@echo "  material-icons-add     - Download and add icons (ICONS=...)"
	@echo "  material-icons-convert - Convert SVGs to C arrays (SVGS=...)"

# Documentation screenshots: every app entry in docs/images/doc-screenshots.yml,
# headless (scripts/doc_screenshots.py). ONLY='<glob>' narrows it to some paths.
DOC_SCREENSHOTS_PY := $(if $(wildcard .venv/bin/python3),.venv/bin/python3,python3)
.PHONY: doc-screenshots screenshots
doc-screenshots: $(BIN)
	$(Q)$(ECHO) "$(CYAN)Regenerating doc screenshots$(if $(ONLY), matching $(ONLY))...$(RESET)"
	$(Q)$(DOC_SCREENSHOTS_PY) scripts/doc_screenshots.py $(if $(ONLY),--only '$(ONLY)')
	$(Q)$(DOC_SCREENSHOTS_PY) scripts/gen_gallery.py
screenshots: doc-screenshots

# =============================================================================
# Symbol extraction and stripping (for crash backtrace resolution)
# Runs automatically for cross-compiled builds (STRIP_BINARY=yes).
# Extracts symbol maps first, then strips — preserving debug info for
# offline crash resolution while keeping the deployed binary small.
#
# Artifacts produced (uploaded to R2 by CI):
#   .sym    — nm -nC output for fast function-name lookup
#   .debug  — DWARF debug info for addr2line (file:line, inlined frames)
# =============================================================================
OBJCOPY_CMD := $(CROSS_COMPILE)objcopy
READELF_CMD := $(CROSS_COMPILE)readelf

# Writes $(1).sym and $(1).debug from binary $(1) while it still has a symbol
# table. Every build reaches this step, including one that relinked nothing, and
# by then the binary is the stripped one from the last build: reading it again
# would overwrite the maps with empty files. So a stripped binary keeps the maps
# its link wrote, and a stripped binary with no map, or an empty map, fails the
# build, since crash reports from it could not be symbolized.
define extract-symbols
	@if $(READELF_CMD) -S $(1) | grep -q '\.symtab'; then \
		$(NM_CMD) -nC $(1) > $(1).sym && \
		$(OBJCOPY_CMD) --only-keep-debug $(1) $(1).debug && \
		echo "Symbol map: $(1).sym, debug info: $(1).debug"; \
	elif [ -s $(1).sym ]; then \
		echo "$(1) is already stripped; keeping the symbol map from its link"; \
	else \
		echo "$(RED)$(BOLD)ERROR: $(1) has no symbol table and no symbol map from its link$(RESET)"; \
		exit 1; \
	fi
	@test -s $(1).sym || { echo "$(RED)$(BOLD)ERROR: $(1).sym is empty$(RESET)"; exit 1; }
endef

symbols: $(TARGET)
ifeq ($(STRIP_BINARY),yes)
	$(call extract-symbols,$(TARGET))
ifeq ($(STATIC_PTHREAD_CHECK),yes)
	$(Q)scripts/check_static_pthread_symbols.sh $(TARGET).sym
endif
else
	@echo "STRIP_BINARY not set — skipping symbol extraction"
endif

# SDL builds have no splash or watchdog: they exist to own a framebuffer.
STRIP_AUX_BINS = $(if $(SPLASH_BUILD),$(SPLASH_BIN)) $(if $(WATCHDOG_BUILD),$(WATCHDOG_BIN))

# strip must wait for the aux binaries it strips: under -j, splash/watchdog can
# still be linking when strip runs. Those prerequisites are declared after
# mk/splash.mk and mk/watchdog.mk define them; named here they expand empty.
strip: symbols
ifeq ($(STRIP_BINARY),yes)
	$(STRIP_CMD) $(TARGET) $(STRIP_AUX_BINS)
	@echo "Stripped: $(TARGET) $(STRIP_AUX_BINS)"
else
	@echo "STRIP_BINARY not set — skipping strip"
endif

# Strict build - treat warnings as errors (for CI)
# This catches issues that would otherwise slip through
strict:
	@echo "$(CYAN)$(BOLD)Building with strict warnings (-Werror)...$(RESET)"
	$(Q)$(MAKE) WERROR=1 all

# Run all quality checks (same as CI and pre-commit)
quality:
	@echo "$(CYAN)$(BOLD)Running quality checks...$(RESET)"
	$(Q)./scripts/quality-checks.sh

# Generated contributors header — sourced from CONTRIBUTORS.txt (committed)
# so cross-compile Docker builds and shallow CI checkouts produce correct output.
CONTRIBUTORS_H := $(BUILD_DIR)/generated/contributors.h
# Lines from this marker down in CONTRIBUTORS.txt are hand-maintained.
CONTRIB_MARKER := \# --- no commit, but this exists because of them ---

$(CONTRIBUTORS_H): CONTRIBUTORS.txt scripts/gen-contributors.sh
	$(Q)BUILD_DIR=$(BUILD_DIR) ./scripts/gen-contributors.sh

# Generated git-hash header. The generator runs every build (there is no single
# file to depend on: HEAD, packed-refs and worktree .git indirection all move
# independently) but rewrites the header only when the hash actually changes, so
# an unchanged HEAD leaves helix_version.o alone.
GIT_HASH_H := $(BUILD_DIR)/generated/helix_git_hash.h

.PHONY: force-git-hash
force-git-hash:

$(GIT_HASH_H): force-git-hash
	$(Q)BUILD_DIR=$(BUILD_DIR) ./scripts/gen-git-hash.sh

# Named explicitly rather than left to the .d file: on a clean tree the header
# does not exist yet, and the generic pattern rule would compile before it is
# written. OBJ_DIR follows the sanitizer variants, so this covers those too.
$(OBJ_DIR)/core/helix_version.o: $(GIT_HASH_H)

# Generated list of the static name="..." attributes in ui_xml, which tap
# telemetry accepts as control names. Rewritten only when the list changes.
XML_NAMES_INC := $(BUILD_DIR)/generated/xml_static_names.inc

$(XML_NAMES_INC): $(shell find ui_xml -name '*.xml' 2>/dev/null) scripts/gen-xml-names.sh
	$(Q)BUILD_DIR=$(BUILD_DIR) ./scripts/gen-xml-names.sh

$(OBJ_DIR)/ui/ui_tap_audit.o: $(XML_NAMES_INC)

# Refresh CONTRIBUTORS.txt from git history (respects .mailmap).
# Unions primary authors (%aN) with Co-authored-by trailer names so pair- and
# co-authored work is credited too, minus the names in .contributors-exclude
# (authors none of whose code ships any more). Run before release to pick up new
# contributors, then commit the result.
.PHONY: update-contributors
update-contributors:
	@# Everything from MARKER down is hand-maintained (people with no commit:
	@# field testers, bug reporters, firmware authors) and is preserved verbatim.
	@sed -n '/^$(CONTRIB_MARKER)$$/,$$p' CONTRIBUTORS.txt > $(BUILD_DIR)/.contrib-extras 2>/dev/null || true
	@{ \
		git -c safe.directory='*' log --format='%aN'; \
		git -c safe.directory='*' log --format='%(trailers:key=Co-authored-by,valueonly,unfold)' \
			| sed '/^$$/d' \
			| git -c safe.directory='*' check-mailmap --stdin 2>/dev/null \
			| sed -E 's/ *<[^>]*>//'; \
	} | sort -u \
		| grep -ivE 'bot\b|\[bot\]|dependabot|github-actions|claude' \
		| awk 'length >= 2' \
		| awk 'NR == FNR { if ($$0 !~ /^#/ && $$0 != "") skip[$$0] = 1; next } !($$0 in skip)' \
			.contributors-exclude - > CONTRIBUTORS.txt
	@if [ -s $(BUILD_DIR)/.contrib-extras ]; then cat $(BUILD_DIR)/.contrib-extras >> CONTRIBUTORS.txt; fi
	@rm -f $(BUILD_DIR)/.contrib-extras
	@echo "$(GREEN)✓ CONTRIBUTORS.txt updated ($$(wc -l < CONTRIBUTORS.txt) contributors)$(RESET)"
	@echo "  Review the diff and commit: git diff CONTRIBUTORS.txt"

# Include modular makefiles
include mk/deps.mk
include mk/patches.mk
include mk/translations.mk
include mk/build-lock.mk
include mk/tests.mk
include mk/images.mk
include mk/format.mk
include mk/tools.mk
include mk/implib.mk
include mk/display-lib.mk
include mk/bluetooth.mk
include mk/splash.mk
include mk/filaments.mk
include mk/watchdog.mk
include mk/verify.mk
ifeq ($(STRIP_BINARY),yes)
strip: $(STRIP_AUX_BINS)
endif
ifdef PI_DUAL_LINK
include mk/pi-dual-link.mk
endif
# The objects the EGL presentation path adds to the DRM link; empty where the
# binary carries none.
EGL_PATH_OBJS :=
ifeq ($(ENABLE_EGL_RUNG),yes)
include mk/egl-link.mk
endif
include mk/hotcode.mk
include mk/rules.mk

# Debug helpers — print computed variables for bats tests.
.PHONY: print-ldflags print-target-ldflags print-strip print-target-cflags print-cxxflags
print-ldflags:
	@echo "$(LDFLAGS)"
print-target-ldflags:
	@echo "$(TARGET_LDFLAGS)"
print-strip:
	@echo "STRIP_BINARY=$(STRIP_BINARY)"
print-target-cflags:
	@echo "$(TARGET_CFLAGS)"
print-cxxflags:
	@echo "$(CXXFLAGS)"

# Generic accessor, so a gate that needs a variable no one has printed before
# does not need a new target here. `make print-var-SUBMODULE_CXXFLAGS`.
print-var-%:
	@echo "$($*)"

# The compile command for a source, as its object rule's .ccj records it:
#   make print-compile-command F=src/print/foo.cpp [F="a.cpp b.cpp"]
# One line per source, `<compiler> <flags> -c <source>`, printed through the
# shell exactly as emit-compile-command (mk/rules.mk) captures it. A source no
# rule compiles prints nothing and fails; add -k to get the others' lines anyway.
# Nothing is built: the targets below have no prerequisites, though parsing this
# Makefile writes the stamps every invocation writes ($(FLAGS_STAMP), the patch id
# and ABI stamps).
# scripts/compile_command.py reads it for a tree whose compile database is
# missing or was recorded by another version.
#
# Each entry pairs a source pattern with the *_COMPILE function of the rule that
# compiles it, ordered as make chooses between those rules (shortest stem first).
PRINT_COMPILE_RULES := \
	$(SRC_DIR)/bluetooth/%.cpp=BT_COMPILE \
	$(SRC_DIR)/%.cpp=APP_CXX_COMPILE \
	$(SRC_DIR)/%.mm=APP_CXX_COMPILE \
	$(SRC_DIR)/%.c=APP_C_COMPILE \
	$(addsuffix =TEST_COMPILE,$(patsubst $(OBJ_DIR)/tests/%.o,$(TEST_DIR)/%.cpp,$(UI_TEST_UTILS_OBJ) $(LVGL_TEST_FIXTURE_OBJ) $(HELIX_TEST_FIXTURE_OBJ) $(TEST_FIXTURES_OBJ) $(LVGL_UI_TEST_FIXTURE_OBJ))) \
	$(TEST_UNIT_DIR)/application/%.cpp=TEST_APP_COMPILE \
	$(TEST_UNIT_DIR)/%.cpp=TEST_COMPILE \
	$(TEST_MOCK_DIR)/%.cpp=TEST_MOCK_COMPILE \
	$(TEST_DIR)/test_main.cpp=TEST_MAIN_COMPILE \
	$(TEST_DIR)/catch_amalgamated.cpp=CATCH2_COMPILE \
	$(addsuffix =LVGL_GLES_COMPILE,$(LVGL_OPENGLES_CXX_SRCS)) \
	$(LVGL_DIR)/%.c=LVGL_C_COMPILE \
	$(LVGL_DIR)/%.cpp=LVGL_CXX_COMPILE \
	$(HELIX_XML_DIR)/%.c=HELIX_XML_COMPILE \
	$(if $(SPDLOG_DIR),$(SPDLOG_DIR)/src/%.cpp=SPDLOG_COMPILE) \
	$(LV_MARKDOWN_DIR)/%.c=LV_MARKDOWN_COMPILE \
	$(QUIRC_DIR)/%.c=QUIRC_COMPILE \
	$(MONOCYPHER_DIR)/%.c=MONOCYPHER_COMPILE \
	$(MLDSA_DIR)/%.c=PQ_COMPILE \
	$(SLHDSA_DIR)/%.c=PQ_COMPILE \
	$(LIBYUV_DIR)/%.cc=LIBYUV_COMPILE \
	$(VTERM_DIR)/%.c=VTERM_COMPILE \
	$(LUA_DIR)/%.c=LUA_COMPILE \
	assets/fonts/%.c=FONT_COMPILE
print_compile_rule = $(firstword $(foreach r,$(PRINT_COMPILE_RULES),$(if $(filter $(firstword $(subst =, ,$(r))),$(1)),$(lastword $(subst =, ,$(r))))))

.PHONY: print-compile-command
print-compile-command: $(addsuffix .pcc,$(addprefix print-compile-command/,$(F)))
	@$(if $(strip $(F)),:,echo "usage: make print-compile-command F=<source>" >&2; exit 2)

print-compile-command/%.pcc:
	@$(if $(call print_compile_rule,$*),printf '%s\n' "$(call $(call print_compile_rule,$*)) -c $*",echo "print-compile-command: no rule compiles $*" >&2; exit 1)

# A recipe runs with its own target's variables and those it inherits as a
# prerequisite, and these print targets are neither the object nor a prerequisite
# of the test binary, so the target-specific flags those carry are added here.
$(foreach f,$(F),$(if $(filter $(LFS_OBJS),$(f:$(SRC_DIR)/%.cpp=$(OBJ_DIR)/%.o)),$(eval print-compile-command/$(f).pcc: override CXXFLAGS += $(LFS_CXXFLAGS))))
$(foreach f,$(F),$(if $(and $(SCREENSAVER_CXXFLAGS),$(filter $(SCREENSAVER_OBJS),$(f:$(SRC_DIR)/%.cpp=$(OBJ_DIR)/%.o))),$(eval print-compile-command/$(f).pcc: override CXXFLAGS += $(SCREENSAVER_CXXFLAGS))))
$(foreach f,$(filter $(TEST_DIR)/%,$(F)),$(eval print-compile-command/$(f).pcc: override CXXFLAGS += $(TEST_BIN_CXXFLAGS)))

# What an object rule needs in place before its compiler can read the source:
# patched submodules, the third-party ABI stamp, the flags stamp, libhv's
# generated headers (with the archive whose build installs them) and the
# generated headers under $(BUILD_DIR)/generated. A syntax-only check of a tree
# that was never built makes this and nothing else.
.PHONY: compile-prereqs
compile-prereqs: lv_conf.h $(LIBHV_LIB) $(LIBHV_JSON_HEADER) $(PATCHES_STAMP) $(ABI_STAMP) $(FLAGS_STAMP) $(PATCH_MARKER_STAMP) $(CONTRIBUTORS_H) $(GIT_HASH_H) $(XML_NAMES_INC)

# =============================================================================
# Install target — stages binary + assets under $(DESTDIR)/opt/helixscreen/
#
# Used by external buildroot/yocto/debian packaging (e.g. kmod's helixscreen.mk).
# DESTDIR is mandatory; no system-wide install supported (by design — HelixScreen
# runs as a dedicated embedded UI, not a general-purpose package).
#
# Layout:
#   $(DESTDIR)/opt/helixscreen/
#     bin/          helix-screen, helix-splash, helix-watchdog, libhelix-bluetooth.so (if built)
#     ui_xml/       runtime XML layouts (components, panels) and compact translation packs
#     assets/
#       fonts/      (only tiers enabled for this platform)
#       images/     LVGL bitmaps, SVGs
#       sounds/     platform-compatible sounds
#       config/     default printer database, presets, platform hooks
#     certs/        ca-certificates.crt (for HTTPS, if bundled)
#
# Runtime writable state (config, cache, logs) is NOT installed. Init scripts
# create /data/helixscreen/{config,cache,log}/ on first boot.
# =============================================================================
.PHONY: install
install: translation-packs
	@if [ -z "$(DESTDIR)" ]; then \
		echo "$(RED)error: DESTDIR is required (e.g. make install DESTDIR=/tmp/staging)$(RESET)" >&2; \
		exit 1; \
	fi
	@if [ -z "$(BUILD_SUBDIR)" ]; then \
		echo "$(RED)error: PLATFORM_TARGET must be set (e.g. PLATFORM_TARGET=ad5m-br)$(RESET)" >&2; \
		exit 1; \
	fi
	@if [ ! -x "$(BIN_DIR)/helix-screen" ]; then \
		echo "$(RED)error: $(BIN_DIR)/helix-screen not found — run '$(MAKE) PLATFORM_TARGET=$(PLATFORM_TARGET)' first$(RESET)" >&2; \
		exit 1; \
	fi
	@echo "$(BOLD)Installing to $(DESTDIR)/opt/helixscreen/$(RESET)"
	@install -d "$(DESTDIR)/opt/helixscreen/bin"
	@install -m 0755 "$(BIN_DIR)/helix-screen" "$(DESTDIR)/opt/helixscreen/bin/helix-screen"
	@if [ -x "$(BIN_DIR)/helix-splash" ]; then \
		install -m 0755 "$(BIN_DIR)/helix-splash" "$(DESTDIR)/opt/helixscreen/bin/helix-splash"; \
	fi
	@if [ -x "$(BIN_DIR)/helix-watchdog" ]; then \
		install -m 0755 "$(BIN_DIR)/helix-watchdog" "$(DESTDIR)/opt/helixscreen/bin/helix-watchdog"; \
	fi
	@# Bluetooth plugin: BluetoothLoader dlopen()s it from the binary's own directory.
	@if [ -f "$(BIN_DIR)/libhelix-bluetooth.so" ]; then \
		install -m 0755 "$(BIN_DIR)/libhelix-bluetooth.so" "$(DESTDIR)/opt/helixscreen/bin/libhelix-bluetooth.so"; \
	fi
	@echo "  → binaries"
	@# ui_xml: copy tree, then prune source-tree build scaffolding that isn't runtime data.
	@install -d "$(DESTDIR)/opt/helixscreen/ui_xml"
	@cp -a ui_xml/. "$(DESTDIR)/opt/helixscreen/ui_xml/"
	@find "$(DESTDIR)/opt/helixscreen/ui_xml" \
		\( -name '*.c' -o -name '*.h' -o -name 'CMakeLists.txt' -o -name '*.cmake' \) \
		-type f -delete
	@# The app reads the compact translation packs; the XML they come from stays behind.
	@python3 scripts/compact_translation_pack.py ship ui_xml/translations "$(DESTDIR)/opt/helixscreen/ui_xml/translations"
	@echo "  → ui_xml/"
	@# assets: fonts, images, sounds, config, plus root-level runtime files
	@install -d "$(DESTDIR)/opt/helixscreen/assets"
	@if [ -d assets/fonts ]; then cp -a assets/fonts "$(DESTDIR)/opt/helixscreen/assets/"; fi
	@if [ -d assets/images ]; then cp -a assets/images "$(DESTDIR)/opt/helixscreen/assets/"; fi
	@if [ -d assets/sounds ]; then cp -a assets/sounds "$(DESTDIR)/opt/helixscreen/assets/"; fi
	@if [ -d assets/config ]; then cp -a assets/config "$(DESTDIR)/opt/helixscreen/assets/"; fi
	@# the shipped toolpaths of the skew ring and the test cube
	@if [ -d assets/skew_ring ]; then cp -a assets/skew_ring "$(DESTDIR)/opt/helixscreen/assets/"; fi
	@if [ -d assets/test_cube ]; then cp -a assets/test_cube "$(DESTDIR)/opt/helixscreen/assets/"; fi
	@# filaments.json: unified filament catalog, loaded on demand by FilamentCatalog
	@if [ -f assets/filaments.json ]; then cp -a assets/filaments.json "$(DESTDIR)/opt/helixscreen/assets/"; fi
	@echo "  → assets/"
	@# certs (optional — only present after `make armv7-docker` fetched them)
	@if [ -f "$(BUILD_DIR)/certs/ca-certificates.crt" ]; then \
		install -d "$(DESTDIR)/opt/helixscreen/certs"; \
		install -m 0644 "$(BUILD_DIR)/certs/ca-certificates.crt" "$(DESTDIR)/opt/helixscreen/certs/"; \
		echo "  → certs/"; \
	fi
	@echo "$(GREEN)Install complete: $(DESTDIR)/opt/helixscreen/$(RESET)"

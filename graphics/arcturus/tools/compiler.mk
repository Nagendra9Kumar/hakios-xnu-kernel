# tools/compiler.mk: Mesa's compiler libraries linked into the driver, on the
# host (the tests) and for iOS (the phone compiles the image's own .metallib
# files where they are). Included by the main Makefile.
#
# SPDX-License-Identifier: MIT
#
#   make compiler-smoke       build out/host/compiler-smoke against the host Mesa build and run it on
#                             tools/kernels/fill_id.ll: device row, AIR -> NIR, NIR -> ir3, the listing
#   make ios-compiler-smoke   cross-compile the same program and link it with the iOS archives into
#                             out/ios/compiler-smoke (a Mach-O; not run: there is no phone here)
#
# What the main Makefile takes from here:
#   ARCTURUS_ENGINE_MESA_CXXFLAGS      the -isystem includes (source + generated dirs, src/compiler/air among
#                                   them) and the -D set the host Mesa build compiled its own objects with
#   ARCTURUS_ENGINE_MESA_LIBS          libair + the ir3/nir/util archives of that build, -lz -lm -pthread
#   ARCTURUS_ENGINE_IOS_MESA_CXXFLAGS  the same for the iOS cross build (its own -D set: no glibc, has sysctl)
#   ARCTURUS_ENGINE_IOS_MESA_LIBS      the same archives of the cross build, -lz -lm (ld64 needs no group)
#
# The host half reuses kernels.mk's variables (MESA_SRC, MESA_BUILD, MESA_DEFS,
# MESA_INC, MESA_ARCHIVE_PATHS, MESA_LIBS): that file is included here when the
# Makefile has not done so already, and nothing in it is redefined. The iOS half
# mirrors them with IOS_ names against the cross build.
ifeq ($(origin MESA_INC), undefined)
include tools/kernels.mk
endif

# --- host ---------------------------------------------------------------------
ifneq ($(strip $(MALI)),)
# Mali-G720 (PAN_ARCH=12) uses Mesa 26.2.5 + Panfrost archives + libair.a.
MALI_MESA_ROOT   ?= $(XNUDEPS)/build/mesa
MESA_SRC          = $(MALI_MESA_ROOT)/mesa-26.2.5
MESA_BUILD        = $(MALI_MESA_ROOT)/build-host
MALI_ARCHIVE_PATHS = \
	src/compiler/air/libair.a \
	src/panfrost/compiler/libpanfrost_compiler.a \
	src/panfrost/compiler/bifrost/libpanfrost_bifrost.a \
	src/panfrost/compiler/bifrost/libpanfrost_bifrost_disasm.a \
	src/panfrost/compiler/bifrost/valhall/libpanfrost_valhall_disasm.a \
	src/panfrost/compiler/midgard/libpanfrost_midgard.a \
	src/panfrost/compiler/midgard/libpanfrost_midgard_disasm.a \
	src/panfrost/lib/libpanfrost_lib.a \
	src/panfrost/lib/libpan-arch-v12.a \
	src/panfrost/lib/libpan-format-v12.a \
	src/panfrost/model/libpanfrost_model_lib.a \
	src/panfrost/shared/libpanfrost_shared.a \
	src/compiler/nir/libnir.a \
	src/compiler/libcompiler.a \
	src/util/libmesa_util.a \
	src/util/libmesa_util_simd.a \
	src/util/blake3/libblake3.a \
	src/c11/impl/libmesa_util_c11.a
MALI_MESA_DEFS := $(shell grep -s -m1 -A4 '^build src/compiler/air/libair.a.p/air_to_nir.c.o:' $(MESA_BUILD)/build.ninja \
	| grep -m1 ' ARGS = ' | tr ' ' '\n' | grep '^-D' | tr '\n' ' ')
MALI_MESA_INC = \
	-isystem $(MESA_SRC)/src -isystem $(MESA_SRC)/include \
	-isystem $(MESA_SRC)/src/compiler -isystem $(MESA_SRC)/src/compiler/nir \
	-isystem $(MESA_SRC)/src/compiler/air \
	-isystem $(MESA_SRC)/src/gallium/include \
	-isystem $(MESA_SRC)/src/panfrost -isystem $(MESA_SRC)/src/panfrost/lib \
	-isystem $(MESA_SRC)/src/panfrost/compiler -isystem $(MESA_SRC)/src/panfrost/model \
	-isystem $(MESA_SRC)/src/panfrost/shared \
	-isystem $(MESA_BUILD)/src -isystem $(MESA_BUILD)/src/compiler -isystem $(MESA_BUILD)/src/compiler/nir \
	-isystem $(MESA_BUILD)/src/panfrost -isystem $(MESA_BUILD)/src/panfrost/lib \
	-isystem $(MESA_BUILD)/src/panfrost/genxml -isystem $(MESA_BUILD)/src/panfrost/compiler
ARCTURUS_ENGINE_MESA_CXXFLAGS = $(MALI_MESA_DEFS) $(MALI_MESA_INC) -DPAN_ARCH=12
ifeq ($(shell uname),Darwin)
ARCTURUS_ENGINE_MESA_LIBS = $(addprefix $(MESA_BUILD)/,$(MALI_ARCHIVE_PATHS)) -lz -lm -pthread
else
ARCTURUS_ENGINE_MESA_LIBS = -Wl,--start-group $(addprefix $(MESA_BUILD)/,$(MALI_ARCHIVE_PATHS)) -Wl,--end-group -lz -lm -pthread
endif
else
# The front end's own include dir: `#include "nir_air.h"` as the Mesa tools do.
ARCTURUS_ENGINE_MESA_CXXFLAGS = $(MESA_DEFS) $(MESA_INC) -isystem $(MESA_SRC)/src/compiler/air
# libair first in the group: it needs nir and util, nothing needs it but the driver.
ARCTURUS_ENGINE_MESA_LIBS = -Wl,--start-group $(MESA_BUILD)/src/compiler/air/libair.a $(MESA_ARCHIVES) -Wl,--end-group -lz -lm -pthread
endif

# --- iOS ----------------------------------------------------------------------
# The cross build: Mesa built for arm64 iOS by darwin's tools/mk-mesa.sh (meson
# cross file xnu-deps/build/mesa/cross.ini, the same xnu-clang the Makefile
# uses), with the AIR front end from darwin's tools/mesa/air copied in. Its
# libair.a is not a target of the default build (nothing of libOSMesa links it):
# `ninja -C <build> src/compiler/air/libair.a` once after mk-mesa.sh. Override
# IOS_MESA_SRC and IOS_MESA_BUILD for a build elsewhere.
IOS_MESA_ROOT  ?= $(XNUDEPS)/build/mesa
ifneq ($(strip $(MALI)),)
IOS_MESA_SRC   ?= $(IOS_MESA_ROOT)/mesa-26.2.5
IOS_MESA_BUILD ?= $(IOS_MESA_ROOT)/build-$(IOS_ARCH)
IOS_MESA_DEFS := $(shell grep -s -m1 -A4 '^build src/compiler/air/libair.a.p/air_to_nir.c.o:' $(IOS_MESA_BUILD)/build.ninja \
	| grep -m1 ' ARGS = ' | tr ' ' '\n' | grep '^-D' | tr '\n' ' ')
ifeq ($(strip $(IOS_MESA_DEFS))$(strip $(MESA)),1)
ifneq ($(filter ios darwin ios-compiler-smoke,$(MAKECMDGOALS)),)
$(warning tools/compiler.mk: no -D set for the iOS Mali Mesa 26.2.5 build in $(IOS_MESA_BUILD)/build.ninja)
endif
endif
IOS_MESA_INC = \
	-isystem $(IOS_MESA_SRC)/src -isystem $(IOS_MESA_SRC)/include \
	-isystem $(IOS_MESA_SRC)/src/compiler -isystem $(IOS_MESA_SRC)/src/compiler/nir \
	-isystem $(IOS_MESA_SRC)/src/compiler/air \
	-isystem $(IOS_MESA_SRC)/src/gallium/include \
	-isystem $(IOS_MESA_SRC)/src/panfrost -isystem $(IOS_MESA_SRC)/src/panfrost/lib \
	-isystem $(IOS_MESA_SRC)/src/panfrost/compiler -isystem $(IOS_MESA_SRC)/src/panfrost/model \
	-isystem $(IOS_MESA_SRC)/src/panfrost/shared \
	-isystem $(IOS_MESA_BUILD)/src -isystem $(IOS_MESA_BUILD)/src/compiler -isystem $(IOS_MESA_BUILD)/src/compiler/nir \
	-isystem $(IOS_MESA_BUILD)/src/panfrost -isystem $(IOS_MESA_BUILD)/src/panfrost/lib \
	-isystem $(IOS_MESA_BUILD)/src/panfrost/genxml -isystem $(IOS_MESA_BUILD)/src/panfrost/compiler
ARCTURUS_ENGINE_IOS_MESA_CXXFLAGS = $(IOS_MESA_DEFS) $(IOS_MESA_INC) -DPAN_ARCH=12
ARCTURUS_ENGINE_IOS_MESA_LIBS = $(addprefix $(IOS_MESA_BUILD)/,$(MALI_ARCHIVE_PATHS)) -lz -lm
else
IOS_MESA_SRC   ?= $(IOS_MESA_ROOT)/mesa-25.0.7
IOS_MESA_BUILD ?= $(IOS_MESA_ROOT)/build-$(IOS_ARCH)

# Its -D set, read the same way as the host's (kernels.mk): off the ir3.c.o line
# of its ninja file. It differs from the host's where the libc does (no
# HAVE_SECURE_GETENV, HAVE_BSD_QSORT_R instead of GNU's, HAVE_SYS_SYSCTL_H,
# NDEBUG), and a header compiled with the host's set would declare things the
# iOS objects do not have.
ifeq ($(origin IOS_MESA_DEFS), undefined)
IOS_MESA_DEFS := $(shell grep -s -m1 -A4 '^build src/freedreno/ir3/libfreedreno_ir3.a.p/ir3.c.o:' $(IOS_MESA_BUILD)/build.ninja \
	| grep -m1 ' ARGS = ' | tr ' ' '\n' | grep '^-D' | tr '\n' ' ')
# an empty set compiles Mesa's headers for the wrong libc (c11/threads.h: "Not supported on this platform"): say so, where
# something for iOS is being made with the compiler in
ifeq ($(strip $(IOS_MESA_DEFS))$(strip $(MESA)),1)
ifneq ($(filter ios darwin ios-compiler-smoke,$(MAKECMDGOALS)),)
$(warning tools/compiler.mk: no -D set for the iOS Mesa build in $(IOS_MESA_BUILD)/build.ninja (not built, or XNUDEPS unset?); make ios MESA=1 will not compile)
endif
endif
endif

IOS_MESA_INC = \
	-isystem $(IOS_MESA_SRC)/src -isystem $(IOS_MESA_SRC)/include \
	-isystem $(IOS_MESA_SRC)/src/freedreno -isystem $(IOS_MESA_SRC)/src/freedreno/common \
	-isystem $(IOS_MESA_SRC)/src/compiler -isystem $(IOS_MESA_SRC)/src/compiler/nir \
	-isystem $(IOS_MESA_SRC)/src/compiler/air \
	-isystem $(IOS_MESA_SRC)/src/gallium/include \
	-isystem $(IOS_MESA_BUILD)/src -isystem $(IOS_MESA_BUILD)/src/compiler -isystem $(IOS_MESA_BUILD)/src/compiler/nir \
	-isystem $(IOS_MESA_BUILD)/src/freedreno -isystem $(IOS_MESA_BUILD)/src/freedreno/common \
	-isystem $(IOS_MESA_BUILD)/src/freedreno/isa

ARCTURUS_ENGINE_IOS_MESA_CXXFLAGS = $(IOS_MESA_DEFS) $(IOS_MESA_INC)
# The same archive list as the host's, under the cross build (libmesa_util_sse41.a
# exists there too, empty on arm64, and is harmless). ld64 resolves across all
# archives whatever their order, so there is no group to open. zlib and libm are
# in the iOS SDK (libz.tbd, libm as part of libSystem); nothing in this set
# needs a framework -- those come with libfreedreno_drm, which the driver does
# not link.
ARCTURUS_ENGINE_IOS_MESA_LIBS = $(IOS_MESA_BUILD)/src/compiler/air/libair.a $(addprefix $(IOS_MESA_BUILD)/,$(MESA_ARCHIVE_PATHS)) -lz -lm
endif

# The cross compiler as the main Makefile names it; these are no-ops when it is
# included from there, and let `make -f tools/compiler.mk` work alone.
DARWIN_TREE    ?= ../workspace
XNUDEPS   ?= $(abspath $(DARWIN_TREE))/xnu-deps
IOS_ARCH  ?= arm64
SDK       ?= $(abspath $(firstword $(wildcard $(DARWIN_SDK) $(THEOS)/sdks/iPhoneOS16.5.sdk $(DARWIN_TREE)/xnu-deps/theos-mac/sdks/iPhoneOS16.5.sdk $(HOME)/theos/sdks/iPhoneOS16.5.sdk)))
IOS_CXX   ?= $(XNUDEPS)/host/bin/xnu-clang++ -arch $(IOS_ARCH) -isysroot $(SDK) -miphoneos-version-min=16.0

# --- the smoke program ----------------------------------------------------------
.PHONY: compiler-smoke ios-compiler-smoke

out/host/compiler-smoke: tools/compiler-smoke.cc tools/compiler.mk tools/kernels.mk
	@mkdir -p $(dir $@)
	$(CXX) -std=c++17 -Wall -Wextra -Werror -O1 -g -Iinclude $(ARCTURUS_ENGINE_MESA_CXXFLAGS) -o $@ tools/compiler-smoke.cc $(ARCTURUS_ENGINE_MESA_LIBS)

compiler-smoke: out/host/compiler-smoke out/host/kernels/fill_id.bc
	out/host/compiler-smoke --chip-id $(CHIP_ID) out/host/kernels/fill_id.bc

out/ios/compiler-smoke: tools/compiler-smoke.cc tools/compiler.mk tools/kernels.mk
	@mkdir -p $(dir $@)
	$(IOS_CXX) -std=c++17 -Wall -Wextra -Werror -O2 -Iinclude $(ARCTURUS_ENGINE_IOS_MESA_CXXFLAGS) -o $@ tools/compiler-smoke.cc $(ARCTURUS_ENGINE_IOS_MESA_LIBS)

ios-compiler-smoke: out/ios/compiler-smoke
	file $<

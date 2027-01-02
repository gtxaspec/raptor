# Raptor Streaming System -- top-level build
#
# Usage:
#   make PLATFORM=T31 CROSS_COMPILE=mipsel-linux-
#   make PLATFORM=T31 CROSS_COMPILE=mipsel-linux- rvd ringdump
#   make clean
#
# Required:
#   PLATFORM       - Target SoC: T10, T20, T21, T23, T30, T31, T32, T33, T40, T41, A1, NA51055,
#                    INFINITY6C
#   CROSS_COMPILE  - Cross-compiler prefix

ifeq ($(filter clean distclean build,$(MAKECMDGOALS)),)
ifndef PLATFORM
$(error PLATFORM not set. Use: make PLATFORM=T31 CROSS_COMPILE=mipsel-linux-)
endif
endif

# Sibling repos
HAL_DIR    := ../raptor-hal
IPC_DIR    := ../raptor-ipc
COMMON_DIR := ../raptor-common
COMPY_DIR  := ../compy

# Toolchain
CC     := $(CROSS_COMPILE)gcc
AR     := $(CROSS_COMPILE)ar
STRIP  := $(CROSS_COMPILE)strip

# Common flags for all daemons
EXTRA_CFLAGS ?=
CFLAGS := -Wall -Wextra -Werror
CFLAGS += -std=gnu11 -D_GNU_SOURCE
CFLAGS += -ffunction-sections -fdata-sections
CFLAGS += -DPLATFORM_$(PLATFORM)
CFLAGS += -I$(CURDIR)/$(HAL_DIR)/include
CFLAGS += -I$(CURDIR)/$(IPC_DIR)/include
CFLAGS += -I$(CURDIR)/$(COMMON_DIR)/include
CFLAGS += -I$(CURDIR)/$(COMMON_DIR)/third_party/monocypher

# xburst2 (T40/T41/A1) toolchain uses -mfp64 ABI by default.
# Ensure largefile support matches buildroot target flags.
ifneq ($(filter T40 T41 A1,$(PLATFORM)),)
CFLAGS += -D_LARGEFILE_SOURCE -D_LARGEFILE64_SOURCE -D_FILE_OFFSET_BITS=64
endif

CFLAGS += $(EXTRA_CFLAGS)

# Build info — generate a tiny .o with string constants that each daemon links.
# Uses $(shell) so it runs at Makefile parse time, before any targets.
RSS_BUILD_HASH ?= $(shell git -C $(CURDIR) rev-parse --short HEAD 2>/dev/null || echo unknown)
RSS_BUILD_TIME ?= $(shell date -u '+%Y-%m-%dT%H:%M:%SZ')
RSS_BUILD_OBJ := $(CURDIR)/rss_build_info.o
$(shell printf 'const char *rss_build_hash = "%s";\nconst char *rss_build_time = "%s";\nconst char *rss_build_platform = "%s";\n' \
	'$(RSS_BUILD_HASH)' '$(RSS_BUILD_TIME)' '$(PLATFORM)' > $(CURDIR)/rss_build_info.c)
$(RSS_BUILD_OBJ): $(CURDIR)/rss_build_info.c
	@echo "  CC      rss_build_info.c"
	$(Q)$(CC) $(CFLAGS) -c $< -o $@

# Every daemon links this object for the build banner
RSS_BUILD_LIBS := $(RSS_BUILD_OBJ)

ifeq ($(DEBUG),1)
CFLAGS += -O0 -g
else
# LTO does the whole-program dead-code elimination that lets daemons drop unused
# library code (e.g. libmov write-side funcs in rfs). At -O0 it doesn't, so debug
# builds omit -flto and rely on -ffunction-sections + -Wl,--gc-sections instead.
CFLAGS += -Os -flto -fno-asynchronous-unwind-tables -fmerge-all-constants -fno-ident
endif

ifeq ($(AUDIO_EFFECTS),1)
CFLAGS += -DRAPTOR_AUDIO_EFFECTS
endif

ifeq ($(V4L2_OPENIMP),1)
CFLAGS += -DRAPTOR_V4L2_OPENIMP
endif

ifeq ($(AAC),1)
CFLAGS += -DRAPTOR_AAC
LDFLAGS_AAC_ENC := -lfaac
LDFLAGS_AAC_DEC := -lfaad3
endif

ifeq ($(MP3),1)
CFLAGS += -DRAPTOR_MP3 -DARDUINO
LDFLAGS_MP3 := -lhelix-mp3
endif

ifeq ($(OPUS),1)
CFLAGS += -DRAPTOR_OPUS
LDFLAGS_OPUS := -lopus
endif

ifeq ($(WEBTORRENT),1)
CFLAGS += -DRAPTOR_WEBTORRENT
endif

ifeq ($(V),1)
Q :=
else
Q := @
endif

# Compy include paths (for RSD only)
COMPY_BUILD  := $(CURDIR)/$(COMPY_DIR)/build-mips
COMPY_CFLAGS := -I$(CURDIR)/$(COMPY_DIR)/include \
                -I$(COMPY_BUILD)/_deps/slice99-src \
                -I$(COMPY_BUILD)/_deps/datatype99-src \
                -I$(COMPY_BUILD)/_deps/interface99-src \
                -I$(COMPY_BUILD)/_deps/metalang99-src/include

ifeq ($(TLS),1)
COMPY_CFLAGS += -DCOMPY_HAS_TLS
LDFLAGS_TLS := -lmbedtls -lmbedx509 -lmbedcrypto
endif

# Library file paths (for Make dependencies and build triggers)
LIB_HAL_VIDEO_FILE ?= $(CURDIR)/$(HAL_DIR)/libraptor_hal_video.a
LIB_HAL_AUDIO_FILE ?= $(CURDIR)/$(HAL_DIR)/libraptor_hal_audio.a
LIB_HAL_NN_FILE    ?= $(CURDIR)/$(HAL_DIR)/libraptor_hal_nn.a
LIB_IPC_FILE    ?= $(CURDIR)/$(IPC_DIR)/librss_ipc.so
LIB_COMMON_FILE ?= $(CURDIR)/$(COMMON_DIR)/librss_common.so
LIB_COMPY_FILE  ?= $(COMPY_BUILD)/libcompy.a

# Library link flags (for linker command line)
LIB_HAL_VIDEO ?= $(LIB_HAL_VIDEO_FILE)
LIB_HAL_AUDIO ?= $(LIB_HAL_AUDIO_FILE)
LIB_HAL_NN    ?= $(LIB_HAL_NN_FILE)
LIB_IPC    ?= -L$(CURDIR)/$(IPC_DIR) -lrss_ipc
LIB_COMMON ?= -L$(CURDIR)/$(COMMON_DIR) -lrss_common
LIB_COMPY  ?= $(LIB_COMPY_FILE)

# TLS helper (compiled separately, only linked by daemons that need it).
# Source is in raptor-common (standalone) or sysroot (buildroot).
# Gated on TLS=1: without mbedtls in the sysroot the compile fails,
# and rhd builds HTTP-only (its sources guard on RSS_HAS_TLS).
ifeq ($(TLS),1)
RSS_TLS_SRC := $(firstword $(wildcard $(CURDIR)/$(COMMON_DIR)/src/rss_tls.c) \
                           $(wildcard $(SYSROOT)/usr/share/raptor-common/rss_tls.c))
RSS_TLS_OBJ := $(CURDIR)/rss_tls.o
RSS_TLS_CFLAGS := -DRSS_HAS_TLS
ifneq ($(RSS_TLS_SRC),)
$(RSS_TLS_OBJ): $(RSS_TLS_SRC)
	@echo "  CC      rss_tls.c"
	$(Q)$(CC) $(CFLAGS) -c $< -o $@
endif
else
RSS_TLS_OBJ :=
RSS_TLS_CFLAGS :=
endif

# Sysroot for finding shared libs (set by Buildroot or manually)
SYSROOT ?=
ifneq ($(SYSROOT),)
LDFLAGS_SYSROOT := -L$(SYSROOT)/usr/lib -Wl,-rpath-link,$(SYSROOT)/usr/lib -Wl,-rpath-link,$(SYSROOT)/lib -Wl,--allow-shlib-undefined
else
LDFLAGS_SYSROOT :=
endif

# libc shim — prefer static archive (eliminates .so from device), fall back to shared
SHIM_A := $(firstword $(wildcard $(SYSROOT)/usr/lib/libmuslshim.a $(SYSROOT)/lib/libmuslshim.a \
                                 $(SYSROOT)/usr/lib/libuclibcshim.a $(SYSROOT)/lib/libuclibcshim.a))
ifneq ($(SHIM_A),)
# Static link: pull all symbols (libimp.so resolves them from the executable)
SHIM_LIB := -Wl,--whole-archive $(SHIM_A) -Wl,--no-whole-archive -Wl,--export-dynamic
else
SHIM_LIB := $(if $(wildcard $(SYSROOT)/usr/lib/libmuslshim.so $(SYSROOT)/lib/libmuslshim.so),-lmuslshim,\
             $(if $(wildcard $(SYSROOT)/usr/lib/libuclibcshim.so $(SYSROOT)/lib/libuclibcshim.so),-luclibcshim,))
endif

# libstdc++ linkage (for JZDL, SRT, rsd-555)
ifeq ($(STATIC_STDCXX),1)
LINK_STDCXX := -Wl,-Bstatic -lstdc++ -Wl,-Bdynamic
else
LINK_STDCXX := -lstdc++
endif

# System libs for HAL-linked daemons
ifeq ($(PLATFORM),NA51055)
LDFLAGS_HAL := $(LDFLAGS_SYSROOT) -lvendor_isp -lhdal -lpthread -lrt -lm -ldl -latomic
else ifeq ($(PLATFORM),INFINITY6C)
# SigmaStar: the HAL reaches the MI libraries through dlopen; no vendor library is linked.
LDFLAGS_HAL := $(LDFLAGS_SYSROOT) -lpthread -lrt -lm -ldl -latomic
else
# Shim must come BEFORE Ingenic SDK libs — symbols must be resolved first.
LDFLAGS_HAL := $(LDFLAGS_SYSROOT) $(SHIM_LIB) -limp -lalog -lpthread -lrt -lm -ldl -latomic
endif

# IVS detection libs. JZDL_LIBS= (empty) when the hal runs JZDL models itself
# (raptor-hal built with OJZDL=1): no libjzdl.m.so, no libstdc++.
JZDL_LIBS ?= -ljzdl.m $(LINK_STDCXX)
ifeq ($(IVS_DETECT),1)
CFLAGS += -DIVS_DETECT
LDFLAGS_HAL += $(JZDL_LIBS)
ifeq ($(PERSONDET),1)
CFLAGS += -DPERSONDET
LDFLAGS_HAL += -lpersonDet_inf -ljzdl -Wl,--no-as-needed -lmxu_core -lmxu_imgproc -lmxu_merge -lmxu_video -Wl,--as-needed
endif
endif
LDFLAGS     := $(LDFLAGS_SYSROOT) -lpthread -lrt -latomic

# MIPS page size: Ingenic SoCs use 4KB pages but the toolchain defaults to
# 64KB max-page-size. Mismatched alignment causes SIGBUS on musl/uclibc.
LDFLAGS_HAL += -Wl,-z,max-page-size=0x1000 -Wl,--gc-sections -Wl,--as-needed -Wl,--enable-new-dtags,-rpath,/usr/lib $(if $(DEBUG),,-flto)
LDFLAGS     += -Wl,-z,max-page-size=0x1000 -Wl,--gc-sections -Wl,--as-needed -Wl,--enable-new-dtags,-rpath,/usr/lib $(if $(DEBUG),,-flto)
# rpath-link for local builds (finding .so at link time)
LDFLAGS_HAL += -Wl,-rpath-link,$(CURDIR)/$(IPC_DIR) -Wl,-rpath-link,$(CURDIR)/$(COMMON_DIR)
LDFLAGS     += -Wl,-rpath-link,$(CURDIR)/$(IPC_DIR) -Wl,-rpath-link,$(CURDIR)/$(COMMON_DIR)
LDFLAGS     += $(EXTRA_LDFLAGS)
EXTRA_LDFLAGS ?=
LDFLAGS_HAL += $(EXTRA_LDFLAGS)
LDFLAGS     += $(EXTRA_LDFLAGS)

# live555 include paths (for rsd-555)
LIVE555_SYSROOT ?= $(SYSROOT)
LIVE555_INC := -I$(LIVE555_SYSROOT)/usr/include/liveMedia \
               -I$(LIVE555_SYSROOT)/usr/include/groupsock \
               -I$(LIVE555_SYSROOT)/usr/include/UsageEnvironment \
               -I$(LIVE555_SYSROOT)/usr/include/BasicUsageEnvironment
LIVE555_LIBS ?= $(LIVE555_SYSROOT)/usr/lib/libliveMedia.a \
                $(LIVE555_SYSROOT)/usr/lib/libgroupsock.a \
                $(LIVE555_SYSROOT)/usr/lib/libBasicUsageEnvironment.a \
                $(LIVE555_SYSROOT)/usr/lib/libUsageEnvironment.a

# Targets
DAEMONS := rvd rsd rad rhd rod ric rmr rmd rtd rcd rwd rwc rfs rsp rsr rsd-555
# rai needs libraptor_hal_nn. Novatek has none, and Infinity6C only with its IPU
# backend (raptor-hal built with IPUD=1).
ifeq ($(filter NA51055 INFINITY6C,$(PLATFORM)),)
DAEMONS += rai
else ifeq ($(PLATFORM)$(filter 1,$(IPUD)),INFINITY6C1)
DAEMONS += rai
endif
TOOLS   := raptorctl ringdump rac rlatency rverify

.PHONY: all clean libs $(DAEMONS) $(TOOLS) install

all: libs $(DAEMONS) $(TOOLS)

# Phase 1 quick target
phase1: libs rvd ringdump raptorctl

# -- Libraries --

libs: $(LIB_HAL_VIDEO_FILE) $(LIB_HAL_AUDIO_FILE) $(LIB_IPC_FILE) $(LIB_COMMON_FILE)

# The sibling libraries are built by sub-makes, reached through a phony
# target rather than by a rule on the library files themselves.
#
# A rule whose target is the library and which carries no prerequisites runs
# only when the file is missing, so edits to a sibling's sources never reach
# the daemons here. Only the sub-make knows what its own library depends on,
# and a phony prerequisite is what hands it that decision on every build.
#
# One phony target per sibling, not one per library file: make enters a phony
# target once per run however many targets depend on it, so the raptor-hal
# sub-make cannot run twice concurrently under -j for its two archives.
#
# Each block is guarded on its sibling being present, because these rules
# describe a developer checkout, where raptor-hal, raptor-ipc and raptor-common
# sit next to this tree. A packaged build has no siblings -- each library comes
# from its own package through LIB_*_FILE pointing into the sysroot, where the
# file already exists and nothing here should try to enter a directory that is
# not there. Guarded per library rather than once for all three, because a
# mixture is legal: bisecting one library while the other two come from
# staging.
ifneq ($(wildcard $(HAL_DIR)/Makefile),)
.PHONY: build-raptor-hal
build-raptor-hal:
	@echo "  BUILD   raptor-hal"
	$(Q)$(MAKE) -C $(HAL_DIR) PLATFORM=$(PLATFORM) CROSS_COMPILE=$(CROSS_COMPILE) \
		$(if $(DEBUG),DEBUG=1,) \
		$(if $(HDAL_INCLUDE),HDAL_INCLUDE=$(HDAL_INCLUDE),) \
		$(if $(filter 1,$(V4L2_OPENIMP)),V4L2_OPENIMP=1,)

$(LIB_HAL_VIDEO_FILE) $(LIB_HAL_AUDIO_FILE) $(LIB_HAL_NN_FILE): build-raptor-hal
	@:
endif

ifneq ($(wildcard $(IPC_DIR)/Makefile),)
.PHONY: build-raptor-ipc
build-raptor-ipc:
	@echo "  BUILD   raptor-ipc"
	$(Q)$(MAKE) -C $(IPC_DIR) CC="$(CC)"

$(LIB_IPC_FILE): build-raptor-ipc
	@:
endif

ifneq ($(wildcard $(COMMON_DIR)/Makefile),)
.PHONY: build-raptor-common
build-raptor-common:
	@echo "  BUILD   raptor-common"
	$(Q)$(MAKE) -C $(COMMON_DIR) CC="$(CC)"

$(LIB_COMMON_FILE): build-raptor-common
	@:
endif

# -- Daemons --

rvd: $(LIB_HAL_VIDEO_FILE) $(LIB_IPC_FILE) $(LIB_COMMON_FILE) $(RSS_BUILD_OBJ)
	@echo "  BUILD   rvd"
	$(Q)$(MAKE) -C rvd CC="$(CC)" CFLAGS="$(CFLAGS)" \
		LIBS="$(LIB_HAL_VIDEO) $(LIB_COMMON) $(LIB_IPC) $(RSS_BUILD_LIBS)" \
		LIB_DEPS="$(LIB_HAL_VIDEO_FILE) $(RSS_BUILD_OBJ)" \
		LDFLAGS="$(LDFLAGS_HAL)" Q="$(Q)"

rsd: $(LIB_IPC_FILE) $(LIB_COMMON_FILE) $(LIB_COMPY_FILE) $(RSS_BUILD_OBJ)
	@echo "  BUILD   rsd"
	$(Q)$(MAKE) -C rsd CC="$(CC)" CFLAGS="$(CFLAGS) $(COMPY_CFLAGS)" \
		LIBS="$(LIB_COMMON) $(LIB_IPC) $(LIB_COMPY) $(RSS_BUILD_LIBS)" \
		LDFLAGS="$(LDFLAGS) $(LDFLAGS_TLS) $(LDFLAGS_OPUS) $(LDFLAGS_AAC_DEC)" Q="$(Q)"

rsd-555: $(LIB_IPC_FILE) $(LIB_COMMON_FILE) $(RSS_BUILD_OBJ)
	@echo "  BUILD   rsd-555"
	$(Q)$(MAKE) -C rsd-555 CC="$(CC)" CXX="$(CROSS_COMPILE)g++" CFLAGS="$(CFLAGS)" \
		LIVE555_INC="$(LIVE555_INC)" \
		LIVE555_LIBS="$(LIVE555_LIBS)" \
		LIBS="$(LIB_COMMON) $(LIB_IPC) $(RSS_BUILD_LIBS)" \
		LDFLAGS="$(LDFLAGS)" LINK_STDCXX="$(LINK_STDCXX)" Q="$(Q)"

rad: $(LIB_HAL_AUDIO_FILE) $(LIB_IPC_FILE) $(LIB_COMMON_FILE) $(RSS_BUILD_OBJ)
	@echo "  BUILD   rad"
	$(Q)$(MAKE) -C rad CC="$(CC)" CFLAGS="$(CFLAGS)" \
		LIBS="$(LIB_HAL_AUDIO) $(LIB_COMMON) $(LIB_IPC) $(RSS_BUILD_LIBS)" \
		LDFLAGS="$(LDFLAGS_HAL) $(LDFLAGS_AAC_ENC) $(LDFLAGS_OPUS)" Q="$(Q)"

rhd: $(LIB_IPC_FILE) $(LIB_COMMON_FILE) $(RSS_TLS_OBJ) $(RSS_BUILD_OBJ)
	@echo "  BUILD   rhd"
	$(Q)$(MAKE) -C rhd CC="$(CC)" CFLAGS="$(CFLAGS) $(RSS_TLS_CFLAGS)" \
		LIBS="$(LIB_COMMON) $(LIB_IPC) $(RSS_TLS_OBJ) $(RSS_BUILD_LIBS)" \
		LDFLAGS="$(LDFLAGS) $(LDFLAGS_TLS)" Q="$(Q)"

rod: $(LIB_IPC_FILE) $(LIB_COMMON_FILE) $(RSS_BUILD_OBJ)
	@echo "  BUILD   rod"
	$(Q)$(MAKE) -C rod CC="$(CC)" CFLAGS="$(CFLAGS)" \
		LIBS="$(LIB_COMMON) $(LIB_IPC) -lschrift $(RSS_BUILD_LIBS)" \
		LDFLAGS="$(LDFLAGS)" Q="$(Q)"

ric: $(LIB_IPC_FILE) $(LIB_COMMON_FILE) $(RSS_BUILD_OBJ)
	@echo "  BUILD   ric"
	$(Q)$(MAKE) -C ric CC="$(CC)" CFLAGS="$(CFLAGS)" \
		LIBS="$(LIB_COMMON) $(LIB_IPC) $(RSS_BUILD_LIBS)" \
		LDFLAGS="$(LDFLAGS) -ldl" Q="$(Q)"

rmr: $(LIB_IPC_FILE) $(LIB_COMMON_FILE) $(RSS_BUILD_OBJ)
	@echo "  BUILD   rmr"
	$(Q)$(MAKE) -C rmr CC="$(CC)" CFLAGS="$(CFLAGS)" \
		LIBS="$(LIB_COMMON) $(LIB_IPC) $(RSS_BUILD_LIBS)" \
		LDFLAGS="$(LDFLAGS)" Q="$(Q)"

# rai: the NN daemon (libraptor_hal_nn: no IMP, no video HAL)
rai: $(LIB_HAL_NN_FILE) $(LIB_IPC_FILE) $(LIB_COMMON_FILE) $(RSS_BUILD_OBJ)
	@echo "  BUILD   rai"
	$(Q)$(MAKE) -C rai CC="$(CC)" CFLAGS="$(CFLAGS)" \
		LIBS="$(LIB_HAL_NN) $(LIB_COMMON) $(LIB_IPC) $(RSS_BUILD_LIBS)" \
		LDFLAGS="$(LDFLAGS) -lpthread -lm" Q="$(Q)"

rmd: $(LIB_IPC_FILE) $(LIB_COMMON_FILE) $(RSS_BUILD_OBJ)
	@echo "  BUILD   rmd"
	$(Q)$(MAKE) -C rmd CC="$(CC)" CFLAGS="$(CFLAGS)" \
		LIBS="$(LIB_COMMON) $(LIB_IPC) $(RSS_BUILD_LIBS)" \
		LDFLAGS="$(LDFLAGS)" Q="$(Q)"

rtd: $(LIB_IPC_FILE) $(LIB_COMMON_FILE) $(RSS_BUILD_OBJ)
	@echo "  BUILD   rtd"
	$(Q)$(MAKE) -C rtd CC="$(CC)" CFLAGS="$(CFLAGS)" \
		LIBS="$(LIB_COMMON) $(LIB_IPC) $(RSS_BUILD_LIBS)" \
		LDFLAGS="$(LDFLAGS)" Q="$(Q)"

rcd: $(LIB_IPC_FILE) $(LIB_COMMON_FILE) $(RSS_BUILD_OBJ)
	@echo "  BUILD   rcd"
	$(Q)$(MAKE) -C rcd CC="$(CC)" CFLAGS="$(CFLAGS)" \
		LIBS="$(LIB_COMMON) $(LIB_IPC) $(RSS_BUILD_LIBS)" \
		LDFLAGS="$(LDFLAGS)" Q="$(Q)"

rwd: $(LIB_IPC_FILE) $(LIB_COMMON_FILE) $(LIB_COMPY_FILE) $(RSS_TLS_OBJ) $(RSS_BUILD_OBJ)
	@echo "  BUILD   rwd"
	$(Q)$(MAKE) -C rwd CC="$(CC)" CFLAGS="$(CFLAGS) $(COMPY_CFLAGS) -DMBEDTLS_ALLOW_PRIVATE_ACCESS -DRSS_HAS_TLS" \
		LIBS="$(LIB_COMMON) $(LIB_IPC) $(LIB_COMPY) $(RSS_TLS_OBJ) $(RSS_BUILD_LIBS)" \
		LDFLAGS="$(LDFLAGS) $(LDFLAGS_TLS) $(LDFLAGS_OPUS) $(LDFLAGS_AAC_DEC)" WEBTORRENT=$(WEBTORRENT) Q="$(Q)"

rwc: $(LIB_IPC_FILE) $(LIB_COMMON_FILE) $(RSS_BUILD_OBJ)
	@echo "  BUILD   rwc"
	$(Q)$(MAKE) -C rwc CC="$(CC)" CFLAGS="$(CFLAGS)" \
		LIBS="$(LIB_COMMON) $(LIB_IPC) $(RSS_BUILD_LIBS)" \
		LDFLAGS="$(LDFLAGS)" Q="$(Q)"

LIBMOV_DIR := $(CURDIR)/.deps/media-server/libmov

rfs: $(LIB_IPC_FILE) $(LIB_COMMON_FILE) $(RSS_BUILD_OBJ)
	@echo "  BUILD   rfs"
	$(Q)$(MAKE) -C rfs CC="$(CC)" \
		CFLAGS="$(CFLAGS) -I$(CURDIR)/rad -I$(LIBMOV_DIR)/include -I$(LIBMOV_DIR)/source" \
		LIBS="$(LIB_COMMON) $(LIB_IPC) $(RSS_BUILD_LIBS)" \
		LDFLAGS="$(LDFLAGS) $(LDFLAGS_AAC_ENC) $(LDFLAGS_OPUS) $(LDFLAGS_MP3)" \
		RAD_DIR="$(CURDIR)/rad" LIBMOV_DIR="$(LIBMOV_DIR)" Q="$(Q)"

RSP_CFLAGS := -DRSS_HAS_TLS
RSP_LDFLAGS :=
ifeq ($(AAC),1)
RSP_CFLAGS += -DRAPTOR_AAC_ENC -DRAPTOR_AAC
RSP_LDFLAGS += $(LDFLAGS_AAC_ENC) $(LDFLAGS_AAC_DEC)
endif
ifeq ($(OPUS),1)
RSP_CFLAGS += -DRAPTOR_OPUS
RSP_LDFLAGS += $(LDFLAGS_OPUS)
endif

rsp: $(LIB_IPC_FILE) $(LIB_COMMON_FILE) $(LIB_COMPY_FILE) $(RSS_TLS_OBJ) $(RSS_BUILD_OBJ)
	@echo "  BUILD   rsp"
	$(Q)$(MAKE) -C rsp CC="$(CC)" CFLAGS="$(CFLAGS) $(RSP_CFLAGS) $(COMPY_CFLAGS) -I$(CURDIR)/rmr" \
		RMR_DIR="$(CURDIR)/rmr" \
		LIBS="$(LIB_COMMON) $(LIB_IPC) $(LIB_COMPY) $(RSS_TLS_OBJ) $(RSS_BUILD_LIBS)" \
		LDFLAGS="$(LDFLAGS) $(LDFLAGS_TLS) $(RSP_LDFLAGS)" Q="$(Q)"

LDFLAGS_SRT ?= -lsrt $(LINK_STDCXX) -latomic $(LDFLAGS_TLS)
CFLAGS_SRT  ?= $(if $(SYSROOT),-I$(SYSROOT)/usr/include)

rsr: $(LIB_IPC_FILE) $(LIB_COMMON_FILE) $(RSS_BUILD_OBJ)
	@echo "  BUILD   rsr"
	$(Q)$(MAKE) -C rsr CC="$(CC)" CFLAGS="$(CFLAGS) $(CFLAGS_SRT)" \
		LIBS="$(LIB_COMMON) $(LIB_IPC) $(RSS_BUILD_LIBS)" \
		LDFLAGS="$(LDFLAGS) $(LDFLAGS_SRT)" Q="$(Q)"

# -- Tools --

raptorctl: $(LIB_IPC_FILE) $(LIB_COMMON_FILE) $(RSS_BUILD_OBJ)
	@echo "  BUILD   raptorctl"
	$(Q)$(MAKE) -C raptorctl CC="$(CC)" CFLAGS="$(CFLAGS)" \
		LIBS="$(LIB_COMMON) $(LIB_IPC) $(RSS_BUILD_LIBS)" \
		LDFLAGS="$(LDFLAGS)" Q="$(Q)"

ringdump: $(LIB_IPC_FILE) $(LIB_COMMON_FILE) $(RSS_BUILD_OBJ)
	@echo "  BUILD   ringdump"
	$(Q)$(MAKE) -C ringdump CC="$(CC)" CFLAGS="$(CFLAGS)" \
		LIBS="$(LIB_COMMON) $(LIB_IPC) $(RSS_BUILD_LIBS)" \
		LDFLAGS="$(LDFLAGS)" Q="$(Q)"

rac: $(LIB_IPC_FILE) $(LIB_COMMON_FILE) $(RSS_BUILD_OBJ)
	@echo "  BUILD   rac"
	$(Q)$(MAKE) -C rac CC="$(CC)" CFLAGS="$(CFLAGS)" \
		LIBS="$(LIB_COMMON) $(LIB_IPC) $(RSS_BUILD_LIBS)" \
		LDFLAGS="$(LDFLAGS) $(LDFLAGS_MP3) $(LDFLAGS_AAC_DEC) $(LDFLAGS_OPUS)" Q="$(Q)"

rlatency:
	@echo "  BUILD   rlatency"
	$(Q)$(MAKE) -C rlatency CC="$(CC)" CFLAGS="$(CFLAGS)" \
		LDFLAGS="$(LDFLAGS)" Q="$(Q)"

rverify: $(LIB_IPC_FILE) $(LIB_COMMON_FILE)
	@echo "  BUILD   rverify"
	$(Q)$(MAKE) -C rverify CC="$(CC)" CFLAGS="$(CFLAGS)" \
		LIBS="$(LIB_COMMON) $(LIB_IPC)" LDFLAGS="$(LDFLAGS)" Q="$(Q)"

# -- Collect binaries --

build:
	@mkdir -p build
	@for d in $(DAEMONS) $(TOOLS); do \
		if [ -f $$d/$$d ]; then cp $$d/$$d build/; fi; \
	done
	@echo "  Binaries collected in build/"

# -- Clean --

clean:
	@for d in $(DAEMONS) $(TOOLS); do \
		echo "  CLEAN   $$d"; \
		$(MAKE) -C $$d clean 2>/dev/null || true; \
	done
	rm -f rss_build_info.c rss_build_info.o rss_tls.o
	rm -rf build

distclean: clean
	$(MAKE) -C $(HAL_DIR) clean
	$(MAKE) -C $(IPC_DIR) clean 2>/dev/null || true
	$(MAKE) -C $(COMMON_DIR) clean 2>/dev/null || true

# -- Install --

install:
	install -d $(DESTDIR)/usr/bin
	install -d $(DESTDIR)/etc
	install -d $(DESTDIR)/etc/init.d
	for d in $(DAEMONS); do \
		[ -f $$d/$$d ] && install -m 0755 $$d/$$d $(DESTDIR)/usr/bin/ || true; \
	done
	for t in $(TOOLS); do \
		[ -f $$t/$$t ] && install -m 0755 $$t/$$t $(DESTDIR)/usr/bin/ || true; \
	done
	install -m 0644 config/raptor.conf $(DESTDIR)/etc/raptor.conf
	install -m 0755 config/S31raptor $(DESTDIR)/etc/init.d/S31raptor

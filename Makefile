# brwsr - minimal modern HTML/CSS/JS web browser for Linux and krnl
# Copyright (C) 2026 René Rebe <rene@exactco.de>
# SPDX-License-Identifier: GPL-2.0-only

CXX      ?= g++
OPT      ?= -O2
BUILD    ?= build
BITS     ?=
BITS_FLAG := $(if $(filter 32,$(BITS)),-m32,)
RIVR_BUILD ?= $(if $(or $(filter 32,$(BITS)),$(findstring -m32,$(CXX))),build32,build)

# Feature toggles for Linux host builds (set =0 for pure dependency-free builds)
USE_SDL2     ?= 1
USE_GL       ?= 1
USE_FREETYPE ?= 0
USE_OPENSSL  ?= 1
USE_RIVR_JS  ?= 1

CORE_SRC := \
	src/core/url.cc \
	src/net/tls.cc \
	src/net/http2.cc \
	src/net/quic.cc \
	src/net/public_suffix.cc \
	src/net/security.cc \
	src/net/http.cc \
	src/net/fetch_queue.cc \
	src/net/websocket.cc \
	src/net/webcrypto.cc \
	src/js/wasm.cc \
	src/html/dom.cc \
	src/html/parser.cc \
	src/css/css.cc \
	src/css/invalidation.cc src/css/length_math.cc \
	src/css/style.cc \
	src/layout/layout.cc \
	src/gfx/font.cc \
	src/gfx/image.cc \
	src/gfx/canvas.cc \
	src/gfx/webgl.cc \
	src/gfx/svg.cc \
	src/gfx/svg_filter.cc \
	src/gfx/paint.cc \
	src/gfx/sw_raster.cc \
	src/gfx/blur.cc \
	src/gfx/display_index.cc \
	src/gfx/gradient_ramp.cc \
	src/gfx/path_raster.cc \
	src/gfx/glyph_outline.cc \
	src/gfx/image_sampler.cc \
	src/gfx/layer_ops.cc \
	src/gfx/shape_math.cc \
	src/gfx/tile_cache.cc \
	src/gfx/paint_damage.cc \
	src/gfx/gl_gpu_accel.cc \
	src/gfx/gl_renderer.cc \
	src/media/player.cc \
	src/media/live_stream.cc \
	src/browser/browser.cc

EXTRA_CXXFLAGS ?=
EXTRA_LDFLAGS  ?=

HOST_CXXFLAGS := $(BITS_FLAG) $(OPT) -g -std=c++20 -Wall -Wextra -Werror \
	-fno-exceptions -fno-rtti \
	-Isrc -Ikrnl/include -Ikrnl/user -Ikrnl/lib -MMD -MP $(EXTRA_CXXFLAGS)
HOST_LDFLAGS := $(BITS_FLAG) -lpthread -lm $(EXTRA_LDFLAGS)

ifeq ($(USE_SDL2),1)
	HOST_CXXFLAGS += -DBRWSR_HAS_SDL2
	HOST_LDFLAGS  += -lSDL2
endif
ifeq ($(USE_GL),1)
	HOST_CXXFLAGS += -DBRWSR_HAS_GL
	HOST_LDFLAGS  += -lGL
endif
ifeq ($(USE_FREETYPE),1)
	HOST_CXXFLAGS += -DBRWSR_HAS_FREETYPE -I/usr/include/freetype2
	HOST_LDFLAGS  += -lfreetype
endif
ifeq ($(USE_OPENSSL),1)
	HOST_CXXFLAGS += -DBRWSR_HAS_OPENSSL
	HOST_LDFLAGS  += -lssl -lcrypto
endif

RIVR_LIB :=
RIVR_JS_CXXFLAGS := $(BITS_FLAG) $(OPT) -g -std=c++20 -Wall -Wextra -Werror -fno-exceptions -fno-rtti \
	-Isrc -Ikrnl/include -Ikrnl/user -Ikrnl/lib -isystem rivr -isystem rivr/comp -MD -MP $(EXTRA_CXXFLAGS)

ifeq ($(USE_RIVR_JS),1)
	HOST_MACHINE := $(shell $(CXX) $(BITS_FLAG) -dumpmachine 2>/dev/null)
	HOST_BACKEND := $(if $(filter x86_64% i386% i486% i586% i686%,$(HOST_MACHINE)),X86,$(if $(filter aarch64% arm64%,$(HOST_MACHINE)),ARM,$(if $(filter arm%,$(HOST_MACHINE)),ARM32,$(if $(filter riscv%,$(HOST_MACHINE)),RISCV,$(if $(filter powerpc% ppc%,$(HOST_MACHINE)),PPC,$(if $(filter mips%,$(HOST_MACHINE)),MIPS,$(if $(filter sparc%,$(HOST_MACHINE)),SPARC,$(if $(filter alpha%,$(HOST_MACHINE)),ALPHA,$(if $(filter ia64%,$(HOST_MACHINE)),IA64,$(if $(filter m68k%,$(HOST_MACHINE)),M68K,$(if $(filter hppa%,$(HOST_MACHINE)),HPPA,$(if $(filter sh4% sh%,$(HOST_MACHINE)),SH,X86))))))))))))
	RIVR_JS_CXXFLAGS += -DBRWSR_HAS_RIVR_JS -DRIVR_JS_WASM -isystem rivr/examples/vm -DRIVR_BACKEND_$(HOST_BACKEND)
	RIVR_LIB := rivr/$(RIVR_BUILD)/libwasmjit.a rivr/$(RIVR_BUILD)/librivr-host.a
	HOST_LDFLAGS += -ldl
endif

CORE_OBJ := $(CORE_SRC:%.cc=$(BUILD)/host/%.o)
HOST_OBJ := $(CORE_OBJ) $(BUILD)/host/src/browser/async_host.o $(BUILD)/host/src/js/js_engine.o $(BUILD)/host/src/media/jit_dsp.o $(BUILD)/host/src/platform/platform_linux.o
MAIN_OBJ := $(BUILD)/host/src/main.o
TEST_OBJ := $(patsubst %.cc,$(BUILD)/host/%.o,$(sort $(wildcard tests/test_*.cc)))

.PHONY: all test test-asan test-tsan krnl krnl-link clean FORCE

all: $(BUILD)/brwsr

# rivr's Makefile knows its sources: always ask it, an unchanged library causes no further work
FORCE:
rivr/$(RIVR_BUILD)/librivr-host.a: FORCE
	$(MAKE) -C rivr BUILD=$(RIVR_BUILD) CXX="$(CXX)" CXXFLAGS="$(if $(filter 32,$(BITS)),-m32 )$(OPT) -g" HOST_BACKEND=$(shell echo $(HOST_BACKEND) | tr A-Z a-z) librivr-host

rivr/$(RIVR_BUILD)/libwasmjit.a: rivr/$(RIVR_BUILD)/librivr-host.a FORCE
	$(MAKE) -C rivr BUILD=$(RIVR_BUILD) CXX="$(CXX)" CXXFLAGS="$(if $(filter 32,$(BITS)),-m32 )$(OPT) -g" HOST_BACKEND=$(shell echo $(HOST_BACKEND) | tr A-Z a-z) libwasmjit

$(BUILD)/host/src/js/js_engine.o: src/js/js_engine.cc $(RIVR_LIB)
	@mkdir -p $(dir $@)
	$(CXX) $(RIVR_JS_CXXFLAGS) $(if $(filter 1,$(USE_RIVR_JS)),-Wno-clobbered,) -c -o $@ $<

$(BUILD)/host/src/media/jit_dsp.o: src/media/jit_dsp.cc $(RIVR_LIB)
	@mkdir -p $(dir $@)
	$(CXX) $(RIVR_JS_CXXFLAGS) -c -o $@ $<

$(BUILD)/host/src/net/public_suffix.o: src/net/public_suffix_list.dat

$(BUILD)/host/%.o: %.cc
	@mkdir -p $(dir $@)
	$(CXX) $(HOST_CXXFLAGS) -c -o $@ $<

$(BUILD)/brwsr: $(HOST_OBJ) $(MAIN_OBJ) $(RIVR_LIB)
	@mkdir -p $(dir $@)
	$(CXX) -o $@ $(HOST_OBJ) $(MAIN_OBJ) $(RIVR_LIB) $(HOST_LDFLAGS)

$(BUILD)/test_brwsr: $(HOST_OBJ) $(TEST_OBJ) $(RIVR_LIB)
	@mkdir -p $(dir $@)
	$(CXX) -o $@ $(HOST_OBJ) $(TEST_OBJ) $(RIVR_LIB) $(HOST_LDFLAGS)

test: $(BUILD)/test_brwsr
	$(BUILD)/test_brwsr

test-asan:
	$(MAKE) BUILD=build_asan OPT=-O1 \
		EXTRA_CXXFLAGS="-fsanitize=address,undefined -fno-omit-frame-pointer" \
		EXTRA_LDFLAGS="-fsanitize=address,undefined" \
		test

test-tsan:
	$(MAKE) BUILD=build_tsan OPT=-O1 \
		EXTRA_CXXFLAGS="-fsanitize=thread -fno-omit-frame-pointer" \
		EXTRA_LDFLAGS="-fsanitize=thread" \
		test

# ---------------------------------------------------------------------------
# Native krnl user-space build (freestanding C++20 over wm-srv, libGL, /net)
# ---------------------------------------------------------------------------
ARCH ?= x86_64
KRNL_DIR := $(BUILD)/krnl/$(ARCH)
# krnl's kit for programs outside its tree: compiler, flags and libraries of the architecture
KRNL_SDK := krnl/build/$(ARCH)/sdk.mk
ifneq ($(filter krnl-link krnl-rivr-build krnl-rivr-guest-link $(KRNL_DIR)/%,$(MAKECMDGOALS)),)
include $(KRNL_SDK)
endif
KRNL_APP_CXXFLAGS = -isystem krnl/include/c++ $(KRNL_CXXFLAGS) -O2 -Wall -Wextra -Werror -DBRWSR_HAS_GL -DBRWSR_KRNL \
	-Isrc -isystem krnl/lib -MMD -MP

KRNL_SRC := $(CORE_SRC) src/js/js_engine.cc src/media/jit_dsp.cc src/platform/platform_krnl.cc src/main.cc
KRNL_OBJ := $(KRNL_SRC:%.cc=$(KRNL_DIR)/%.o)

$(KRNL_DIR)/src/net/public_suffix.o: src/net/public_suffix_list.dat

$(KRNL_DIR)/%.o: %.cc
	@mkdir -p $(dir $@)
	$(KRNL_CXX) $(KRNL_APP_CXXFLAGS) -c -o $@ $<

krnl:
	$(MAKE) -C krnl ARCH=$(ARCH) sdk
	$(MAKE) ARCH=$(ARCH) krnl-link

krnl-link: $(KRNL_OBJ)
	$(KRNL_LD) $(KRNL_LDFLAGS) -o $(KRNL_DIR)/brwsr.elf $(KRNL_OBJ) $(KRNL_LIBS)

# The same sources and flags for a host compiler and /bin/rivr on krnl.
KRNL_RIVR ?= rivr
KRNL_RIVR_DIR := $(BUILD)/krnl-rivr$(if $(filter 1,$(KRNL_JS)),-js)/$(ARCH)
KRNL_RIVR_FLAGS := --target x86-64-krnl -ffreestanding -std=c++20 -O2 -fno-exceptions -DBRWSR_HAS_GL -DBRWSR_KRNL \
    -Isrc -Ikrnl/include -Ikrnl/include/c++ -Ikrnl/include/libc -Ikrnl/user -Ikrnl/lib $(KRNL_EXTRA_INCLUDES)
KRNL_RIVR_OBJ := $(KRNL_SRC:%.cc=$(KRNL_RIVR_DIR)/%.o) $(KRNL_C_SRC:%.c=$(KRNL_RIVR_DIR)/%.o)
KRNL_GUEST_DIR ?= obj$(if $(filter 1,$(KRNL_JS)),-js)
# Select the VM portable stack probe. rivr defines __GNUC__ but lacks __builtin_frame_address.
krnl_rivr_flags = $(if $(filter %.c,$(1)),--target x86-64-krnl $(KRNL_C_FLAGS),$(KRNL_RIVR_FLAGS)) $(if $(filter src/js/js_engine.cc,$(1)),$(if $(KRNL_JS_FLAGS),-U__GNUC__ $(KRNL_JS_FLAGS)))
guest_obj = $(KRNL_GUEST_DIR)/$(subst /,_,$(1)).o

ifneq ($(ARCH),x86_64)
ifneq ($(filter krnl-rivr%,$(MAKECMDGOALS)),)
$(error The rivr build currently targets ARCH=x86_64)
endif
endif

# rivr does not emit dependency files. Recompile every source on each build.
.PHONY: force-rivr
force-rivr:
$(KRNL_RIVR_DIR)/%.o: %.cc force-rivr
	@mkdir -p $(@D)
	$(KRNL_RIVR) $(call krnl_rivr_flags,$<) -Ikrnl/rivr/lib/c -c $< -o $@

$(KRNL_RIVR_DIR)/%.o: %.c force-rivr
	@mkdir -p $(@D)
	$(KRNL_RIVR) $(call krnl_rivr_flags,$<) -Ikrnl/rivr/lib/c -c $< -o $@

.PHONY: krnl-rivr krnl-rivr-build krnl-rivr-script krnl-rivr-link krnl-rivr-guest-link
krnl-rivr krnl-rivr-link:
	$(MAKE) -C krnl ARCH=$(ARCH) sdk
	$(MAKE) $(if $(filter krnl-rivr,$@),krnl-rivr-build,krnl-rivr-guest-link)

krnl-rivr-build: $(KRNL_RIVR_OBJ)
	$(KRNL_LD) $(KRNL_LDFLAGS) -o $(KRNL_RIVR_DIR)/brwsr.elf $(KRNL_RIVR_OBJ) $(KRNL_LIBS)

krnl-rivr-script:
	@echo 'mkdir -p $(KRNL_GUEST_DIR) || exit 1'
	@$(foreach src,$(KRNL_SRC) $(KRNL_C_SRC),echo 'rivr $(call krnl_rivr_flags,$(src)) -I/lib/rivr/c -c $(src) -o $(call guest_obj,$(src)) || exit 1';)

krnl-rivr-guest-link:
	@mkdir -p $(KRNL_RIVR_DIR)
	$(KRNL_LD) $(KRNL_LDFLAGS) -o $(KRNL_RIVR_DIR)/brwsr-native.elf $(foreach src,$(KRNL_SRC) $(KRNL_C_SRC),$(call guest_obj,$(src))) $(KRNL_LIBS)

clean:
	rm -rf $(BUILD)

-include $(HOST_OBJ:.o=.d) $(MAIN_OBJ:.o=.d) $(TEST_OBJ:.o=.d) $(KRNL_OBJ:.o=.d)

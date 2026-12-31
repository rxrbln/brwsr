# brwsr - minimal modern HTML/CSS/JS web browser for Linux and krnl
# Copyright (C) 2026 René Rebe <rene@exactco.de>
# SPDX-License-Identifier: GPL-2.0-only

CXX      ?= g++
# For tools that run during the build; CXX may make programs for another machine
HOSTCXX  ?= c++
OPT      ?= -O2
BUILD    ?= build
BITS     ?=
BITS_FLAG := $(if $(filter 32,$(BITS)),-m32,)
RIVR_BUILD ?= $(if $(or $(filter 32,$(BITS)),$(findstring -m32,$(CXX))),build32,build)

HOST_OS  := $(shell uname -s)

# Feature toggles for Linux host builds (set =0 for pure dependency-free builds)
ifeq ($(HOST_OS),Darwin)
# macOS composites with Metal; its OpenGL is deprecated and runs on top of Metal
USE_GL       ?= 0
USE_METAL    ?= 1
# The window, input and audio are native AppKit, Core Animation and Audio Unit code
USE_COCOA    ?= 1
endif
USE_COCOA    ?= 0
ifeq ($(USE_COCOA),1)
USE_SDL2     ?= 0
endif
USE_SDL2     ?= 1
USE_GL       ?= 1
USE_FREETYPE ?= 0
USE_OPENSSL  ?= 1
USE_RIVR_JS  ?= 1

CORE_SRC := \
	src/core/color.cc src/core/css_math.cc src/core/encoding.cc src/core/file_name.cc src/core/memory_profile.cc krnl/lib/encoding/encoding.cc krnl/lib/gfx/blur.cc krnl/lib/gfx/pixel.cc krnl/lib/gfx/effect.cc krnl/lib/gfx/gl.cc \
	src/core/url.cc \
	src/net/tls.cc \
	src/net/http2.cc \
	src/net/quic.cc \
	src/net/public_suffix.cc \
	src/net/security.cc \
	src/net/http.cc src/net/content_decoder.cc \
	src/net/fetch_queue.cc \
	src/net/websocket.cc \
	src/net/webcrypto.cc \
	src/js/wasm.cc \
	src/html/dom.cc src/html/form_values.cc src/html/live_point.cc \
	src/html/parser.cc src/html/tree_builder.cc src/html/xml_entities.cc \
	src/css/css.cc src/css/grammar.cc src/css/rules.cc src/css/rule_text.cc \
	src/css/invalidation.cc src/css/length_math.cc \
	src/css/style.cc \
	src/css/anchor.cc src/css/animation.cc src/css/timeline.cc src/css/transform.cc \
	src/css/computed_text.cc src/css/computed_names.cc src/css/declaration_text.cc src/css/shorthands.cc src/css/math_text.cc src/css/svg_values.cc \
	src/layout/layout.cc src/layout/columns.cc src/layout/field_text.cc src/layout/space3d.cc \
	src/gfx/font.cc \
	src/gfx/font_file.cc src/gfx/font_color.cc src/gfx/font_layout.cc src/gfx/text_run.cc src/gfx/moving_layers.cc \
	src/gfx/system_fonts.cc \
	src/gfx/image.cc \
	src/gfx/canvas.cc \
	src/gfx/webgl.cc \
	src/gfx/svg.cc \
	src/gfx/svg_file.cc \
	src/gfx/svg_filter.cc \
	src/gfx/paint.cc src/gfx/form_controls.cc src/gfx/text_lines.cc \
	src/gfx/sw_raster.cc \
	src/gfx/glyph_units.cc \
	src/gfx/display_index.cc src/gfx/matrix.cc \
	src/gfx/gradient_ramp.cc \
	src/gfx/path_raster.cc \
	src/gfx/clip_shape.cc \
	src/gfx/glyph_outline.cc \
	src/gfx/image_bitmap.cc \
	src/gfx/image_sampler.cc \
	src/gfx/layer_ops.cc \
	src/gfx/shape_math.cc \
	src/gfx/tile_cache.cc \
	src/gfx/paint_damage.cc \
	src/gfx/gl_gpu_accel.cc \
	src/gfx/gl_renderer.cc \
	src/media/codec_speed.cc \
	src/media/media_types.cc \
	src/media/player.cc src/media/audio_output.cc \
	src/media/live_stream.cc \
	src/media/web_audio.cc \
	src/browser/animations.cc \
	src/browser/script_fonts.cc src/browser/svg_query.cc \
	src/browser/rendered_text.cc src/browser/typed_address.cc \
	src/browser/dialog.cc src/browser/page_dialogs.cc src/browser/protocol_handlers.cc \
	src/browser/fullscreen.cc src/browser/navigation.cc src/browser/browser.cc

EXTRA_CXXFLAGS ?=
EXTRA_LDFLAGS  ?=

HOST_CXXFLAGS := $(BITS_FLAG) $(OPT) -g -fno-omit-frame-pointer -std=c++20 -Wall -Wextra -Werror \
	-fno-exceptions -fno-rtti \
	-Isrc -Ikrnl/include -Ikrnl/user -Ikrnl/lib -Irivr/lib -MMD -MP $(EXTRA_CXXFLAGS)
HOST_LDFLAGS := $(BITS_FLAG) -lpthread -lm $(EXTRA_LDFLAGS)

ifeq ($(USE_SDL2),1)
	HOST_CXXFLAGS += -DBRWSR_HAS_SDL2
	HOST_LDFLAGS  += -lSDL2
endif
ifeq ($(USE_GL),1)
	HOST_CXXFLAGS += -DBRWSR_HAS_GL
	HOST_LDFLAGS  += -lGL
endif
ifeq ($(USE_METAL),1)
	HOST_CXXFLAGS += -DBRWSR_HAS_METAL
	HOST_LDFLAGS  += -framework Metal -framework QuartzCore -framework CoreGraphics -framework Foundation
	METAL_OBJ     := $(BUILD)/host/src/gfx/metal_renderer.o $(BUILD)/host/src/gfx/gpu_layers.o
endif
ifeq ($(USE_FREETYPE),1)
	HOST_CXXFLAGS += -DBRWSR_HAS_FREETYPE -I/usr/include/freetype2
	HOST_LDFLAGS  += -lfreetype
endif
ifeq ($(USE_OPENSSL),1)
	HOST_CXXFLAGS += -DBRWSR_HAS_OPENSSL
	HOST_LDFLAGS  += -lssl -lcrypto
endif

# macOS: SDL2 and OpenSSL come from Homebrew (OpenSSL is keg-only, outside the default search path)
ifeq ($(HOST_OS),Darwin)
BREW_PREFIX    ?= $(shell brew --prefix 2>/dev/null)
OPENSSL_PREFIX ?= $(shell brew --prefix openssl 2>/dev/null)
ifneq ($(BREW_PREFIX),)
	HOST_CXXFLAGS += -isystem $(BREW_PREFIX)/include
	HOST_LDFLAGS  += -L$(BREW_PREFIX)/lib
endif
ifneq ($(OPENSSL_PREFIX),)
	HOST_CXXFLAGS += -isystem $(OPENSSL_PREFIX)/include
	HOST_LDFLAGS  += -L$(OPENSSL_PREFIX)/lib
endif
endif

RIVR_LIB :=
RIVR_JS_CXXFLAGS := $(BITS_FLAG) $(OPT) -g -fno-omit-frame-pointer -std=c++20 -Wall -Wextra -Werror -fno-exceptions -fno-rtti \
	-Isrc -Ikrnl/include -Ikrnl/user -Ikrnl/lib -Irivr/lib -isystem $(BUILD)/host/generated -isystem rivr -isystem rivr/comp -MD -MP $(EXTRA_CXXFLAGS)

ifeq ($(USE_RIVR_JS),1)
	HOST_MACHINE := $(shell $(CXX) $(BITS_FLAG) -dumpmachine 2>/dev/null)
	HOST_BACKEND := $(if $(filter x86_64% i386% i486% i586% i686%,$(HOST_MACHINE)),X86,$(if $(filter aarch64% arm64%,$(HOST_MACHINE)),ARM,$(if $(filter arm%,$(HOST_MACHINE)),ARM32,$(if $(filter riscv%,$(HOST_MACHINE)),RISCV,$(if $(filter powerpc% ppc%,$(HOST_MACHINE)),PPC,$(if $(filter mips%,$(HOST_MACHINE)),MIPS,$(if $(filter sparc%,$(HOST_MACHINE)),SPARC,$(if $(filter alpha%,$(HOST_MACHINE)),ALPHA,$(if $(filter ia64%,$(HOST_MACHINE)),IA64,$(if $(filter m68k%,$(HOST_MACHINE)),M68K,$(if $(filter hppa%,$(HOST_MACHINE)),HPPA,$(if $(filter sh4% sh%,$(HOST_MACHINE)),SH,X86))))))))))))
	RIVR_JS_CXXFLAGS += -DBRWSR_HAS_RIVR_JS -DRIVR_JS_WASM -isystem rivr/examples/vm -DRIVR_BACKEND_$(HOST_BACKEND)
	RIVR_LIB := rivr/$(RIVR_BUILD)/libwasmjit.a rivr/$(RIVR_BUILD)/librivr-host.a
	HOST_LDFLAGS += -ldl
endif

ifeq ($(USE_COCOA),1)
	PLATFORM_OBJ := $(BUILD)/host/src/platform/platform_macos.o $(BUILD)/host/src/platform/macos_input.o
	HOST_LDFLAGS += -framework AppKit -framework QuartzCore -framework IOSurface -framework Accelerate -framework AudioToolbox
else
	PLATFORM_OBJ := $(BUILD)/host/src/platform/platform_linux.o
endif

CORE_OBJ := $(CORE_SRC:%.cc=$(BUILD)/host/%.o)
HOST_OBJ := $(BUILD)/host/src/platform/crash_report.o $(CORE_OBJ) $(METAL_OBJ) $(BUILD)/host/src/browser/async_host.o $(BUILD)/host/src/js/js_engine.o $(BUILD)/host/src/js/origin_file.o $(BUILD)/host/src/js/web_storage.o $(BUILD)/host/src/media/jit_dsp.o $(PLATFORM_OBJ)
MAIN_OBJ := $(BUILD)/host/src/main.o
TEST_OBJ := $(patsubst %.cc,$(BUILD)/host/%.o,$(sort $(wildcard tests/test_*.cc)))
ifeq ($(USE_RIVR_JS),1)
$(TEST_OBJ): HOST_CXXFLAGS += -DBRWSR_HAS_RIVR_JS
endif

.PHONY: all test test-asan test-tsan krnl krnl-link clean FORCE

all: $(BUILD)/brwsr

# rivr's Makefile knows its sources: always ask it, an unchanged library causes no further work
FORCE:
rivr/$(RIVR_BUILD)/librivr-host.a: FORCE
	$(MAKE) -C rivr BUILD=$(RIVR_BUILD) CXX="$(CXX)" CXXFLAGS="$(if $(filter 32,$(BITS)),-m32 )$(OPT) -g" HOST_BACKEND=$(shell echo $(HOST_BACKEND) | tr A-Z a-z) librivr-host

rivr/$(RIVR_BUILD)/libwasmjit.a: rivr/$(RIVR_BUILD)/librivr-host.a FORCE
	$(MAKE) -C rivr BUILD=$(RIVR_BUILD) CXX="$(CXX)" CXXFLAGS="$(if $(filter 32,$(BITS)),-m32 )$(OPT) -g" HOST_BACKEND=$(shell echo $(HOST_BACKEND) | tr A-Z a-z) libwasmjit

# This generator runs on the build host, even for MinGW and krnl.
CRASH_CONTEXT := $(wildcard tools/js_crash_context.cc)
$(BUILD)/tools/js_crash_hooks: tools/js_crash_hooks.cc tools/js_crash_hooks.h $(CRASH_CONTEXT)
	@mkdir -p $(dir $@)
	$(HOSTCXX) -std=c++17 -O2 $(if $(CRASH_CONTEXT),-DBRWSR_CRASH_CONTEXT) $(filter %.cc,$^) -o $@

$(BUILD)/host/generated/examples/vm/jsjit.cc: rivr/examples/vm/jsjit.cc $(BUILD)/tools/js_crash_hooks
	@mkdir -p $(dir $@)
	@$(BUILD)/tools/js_crash_hooks < $< > $@.tmp && mv $@.tmp $@

$(BUILD)/host/src/js/js_engine.o: src/js/js_engine.cc $(RIVR_LIB) $(if $(filter 1,$(USE_RIVR_JS)),$(BUILD)/host/generated/examples/vm/jsjit.cc)
	@mkdir -p $(dir $@)
	$(CXX) $(RIVR_JS_CXXFLAGS) $(if $(filter 1,$(USE_RIVR_JS)),-Wno-clobbered -Wno-unknown-warning-option,) -c -o $@ $<

$(BUILD)/host/src/media/jit_dsp.o: src/media/jit_dsp.cc $(RIVR_LIB)
	@mkdir -p $(dir $@)
	$(CXX) $(RIVR_JS_CXXFLAGS) -c -o $@ $<

$(BUILD)/host/src/net/public_suffix.o: src/net/public_suffix_list.dat
$(BUILD)/host/krnl/lib/encoding/encoding.o: krnl/lib/encoding/indexes.dat

# Effects of single pixels have one source, GLSL: krnl's tool makes the C++ for rows of pixels from it
PIXEL_GEN := $(BUILD)/gen/pixel_gen.h
$(PIXEL_GEN): FORCE
	@$(MAKE) -s -C krnl -f lib/gfx/tool/tool.mk O="$(abspath $(BUILD)/gen)" HOSTCXX="$(HOSTCXX)"
PIXEL_OBJ := krnl/lib/gfx/pixel.o krnl/lib/gfx/effect.o krnl/lib/gfx/gl.o # include it
$(PIXEL_OBJ:%=$(BUILD)/host/%): $(PIXEL_GEN)
$(PIXEL_OBJ:%=$(BUILD)/host/%): HOST_CXXFLAGS += -I$(BUILD)/gen

$(BUILD)/host/%.o: %.cc
	@mkdir -p $(dir $@)
	$(CXX) $(HOST_CXXFLAGS) -c -o $@ $<

$(BUILD)/host/%.o: %.mm
	@mkdir -p $(dir $@)
	$(CXX) $(HOST_CXXFLAGS) -fobjc-arc -c -o $@ $<

$(BUILD)/brwsr: $(HOST_OBJ) $(MAIN_OBJ) $(RIVR_LIB)
	@mkdir -p $(dir $@)
	$(CXX) -o $@ $(HOST_OBJ) $(MAIN_OBJ) $(RIVR_LIB) $(HOST_LDFLAGS)

$(BUILD)/test_brwsr: $(HOST_OBJ) $(TEST_OBJ) $(RIVR_LIB)
	@mkdir -p $(dir $@)
	$(CXX) -o $@ $(HOST_OBJ) $(TEST_OBJ) $(RIVR_LIB) $(HOST_LDFLAGS)

# What frames cost: bench_frames [runs], bench_frames churn
$(BUILD)/bench_frames: $(HOST_OBJ) $(BUILD)/host/tests/bench_frames.o $(RIVR_LIB)
	@mkdir -p $(dir $@)
	$(CXX) -o $@ $(HOST_OBJ) $(BUILD)/host/tests/bench_frames.o $(RIVR_LIB) $(HOST_LDFLAGS)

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
KRNL_JS ?= 0
ifeq ($(KRNL_JS),1)
ifneq ($(ARCH),x86_64)
$(error KRNL_JS=1 requires ARCH=x86_64)
endif
KRNL_JS_FLAGS := -isystem $(BUILD)/krnl-generated -DBRWSR_HAS_RIVR_JS -DRIVR_BACKEND_X86 -isystem krnl/rivr -isystem krnl/rivr/comp -isystem krnl/rivr/examples/vm
endif
KRNL_DIR := $(BUILD)/krnl$(if $(filter 1,$(KRNL_JS)),-js)/$(ARCH)
# krnl's kit for programs outside its tree: compiler, flags and libraries of the architecture
KRNL_SDK := krnl/build/$(ARCH)/sdk.mk
ifneq ($(filter krnl-link krnl-rivr-build krnl-rivr-guest-link $(KRNL_DIR)/%,$(MAKECMDGOALS)),)
include $(KRNL_SDK)
endif
KRNL_APP_CXXFLAGS = -isystem krnl/include/c++ $(KRNL_CXXFLAGS) -O2 -gline-tables-only -fno-omit-frame-pointer -Wall -Wextra -Werror -DBRWSR_HAS_GL -DBRWSR_KRNL \
	-Isrc -isystem krnl/lib -isystem rivr/lib -MMD -MP

KRNL_SRC := src/platform/crash_report.cc $(CORE_SRC) src/js/js_engine.cc $(if $(filter 1,$(KRNL_JS)),src/js/origin_file.cc src/js/web_storage.cc) src/media/jit_dsp.cc src/platform/platform_krnl.cc src/main.cc
KRNL_OBJ := $(KRNL_SRC:%.cc=$(KRNL_DIR)/%.o)

ifeq ($(KRNL_JS),1)
$(KRNL_DIR)/src/js/js_engine.o: $(BUILD)/krnl-generated/examples/vm/jsjit.cc
$(BUILD)/krnl-generated/examples/vm/jsjit.cc: krnl/rivr/examples/vm/jsjit.cc $(BUILD)/tools/js_crash_hooks
	@mkdir -p $(dir $@)
	@$(BUILD)/tools/js_crash_hooks < $< > $@.tmp && mv $@.tmp $@
$(KRNL_DIR)/src/js/js_engine.o: KRNL_APP_CXXFLAGS += $(KRNL_JS_FLAGS) -Wno-unknown-warning-option -Wno-deprecated-volatile -Wno-unused-function
endif

$(KRNL_DIR)/src/net/public_suffix.o: src/net/public_suffix_list.dat
$(KRNL_DIR)/krnl/lib/encoding/encoding.o: krnl/lib/encoding/indexes.dat
$(PIXEL_OBJ:%=$(KRNL_DIR)/%): $(PIXEL_GEN)
$(PIXEL_OBJ:%=$(KRNL_DIR)/%): KRNL_APP_CXXFLAGS += -I$(BUILD)/gen

$(KRNL_DIR)/%.o: %.cc
	@mkdir -p $(dir $@)
	$(KRNL_CXX) $(KRNL_APP_CXXFLAGS) -c -o $@ $<

krnl:
	$(MAKE) -C krnl ARCH=$(ARCH) sdk
	$(MAKE) ARCH=$(ARCH) KRNL_JS=$(KRNL_JS) krnl-link

krnl-link: $(KRNL_OBJ)
	$(KRNL_LD) $(KRNL_LDFLAGS) -o $(KRNL_DIR)/brwsr.elf $(KRNL_OBJ) $(KRNL_LIBS)

# The same sources and flags for a host compiler and /bin/rivr on krnl.
KRNL_RIVR ?= rivr
KRNL_RIVR_DIR := $(BUILD)/krnl-rivr$(if $(filter 1,$(KRNL_JS)),-js)/$(ARCH)
ifeq ($(KRNL_JS),1)
$(KRNL_RIVR_DIR)/src/js/js_engine.o krnl-rivr-script: $(BUILD)/krnl-generated/examples/vm/jsjit.cc
endif
KRNL_RIVR_FLAGS := --target x86-64-krnl -ffreestanding -std=c++20 -O2 -fno-exceptions -DBRWSR_HAS_GL -DBRWSR_KRNL \
	-Isrc -isystem krnl/include/c++ -isystem krnl/include/libc -isystem krnl/include -isystem krnl/user -isystem krnl/lib -isystem rivr/lib -I$(BUILD)/gen
KRNL_RIVR_OBJ := $(KRNL_SRC:%.cc=$(KRNL_RIVR_DIR)/%.o)
KRNL_GUEST_DIR ?= obj$(if $(filter 1,$(KRNL_JS)),-js)
krnl_rivr_flags = $(KRNL_RIVR_FLAGS) $(if $(filter src/platform/crash_report.cc,$(1)),$(call crash_flags,krnl/rivr)) $(if $(filter src/js/js_engine.cc,$(1)),$(KRNL_JS_FLAGS))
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
	$(KRNL_RIVR) $(call krnl_rivr_flags,$<) -isystem krnl/rivr/lib/c -c $< -o $@

.PHONY: krnl-rivr krnl-rivr-build krnl-rivr-script krnl-rivr-link krnl-rivr-guest-link
krnl-rivr krnl-rivr-link:
	$(MAKE) -C krnl ARCH=$(ARCH) sdk
	$(MAKE) ARCH=$(ARCH) KRNL_JS=$(KRNL_JS) $(if $(filter krnl-rivr,$@),krnl-rivr-build,krnl-rivr-guest-link)

$(PIXEL_OBJ:%=$(KRNL_RIVR_DIR)/%): $(PIXEL_GEN)
krnl-rivr-build: $(KRNL_RIVR_OBJ)
	$(KRNL_LD) $(KRNL_LDFLAGS) -o $(KRNL_RIVR_DIR)/brwsr.elf $(KRNL_RIVR_OBJ) $(KRNL_LIBS)

krnl-rivr-script: $(PIXEL_GEN)
	@echo 'mkdir -p $(KRNL_GUEST_DIR) || exit 1'
	@$(foreach src,$(KRNL_SRC),echo 'rivr $(call krnl_rivr_flags,$(src)) -isystem /lib/rivr/c -c $(src) -o $(call guest_obj,$(src)) || exit 1';)

krnl-rivr-guest-link:
	@mkdir -p $(KRNL_RIVR_DIR)
	$(KRNL_LD) $(KRNL_LDFLAGS) -o $(KRNL_RIVR_DIR)/brwsr-native.elf $(foreach src,$(KRNL_SRC),$(call guest_obj,$(src))) $(KRNL_LIBS)

clean:
	rm -rf $(BUILD)

-include $(HOST_OBJ:.o=.d) $(MAIN_OBJ:.o=.d) $(TEST_OBJ:.o=.d) $(KRNL_OBJ:.o=.d)

# Standalone conformance probe. Keep token tracing out of normal browser builds.
PROBE_OBJ := $(BUILD)/host/tests/compliance/probe.o $(BUILD)/host/tests/compliance/parser.o
$(BUILD)/host/tests/compliance/parser.o: src/html/parser.cc
	@mkdir -p $(dir $@)
	$(CXX) $(HOST_CXXFLAGS) -DBRWSR_TEST_TOKENIZER -c -o $@ $<

$(BUILD)/compliance-probe: $(PROBE_OBJ) $(BUILD)/host/src/core/url.o $(BUILD)/host/src/core/encoding.o $(BUILD)/host/krnl/lib/encoding/encoding.o $(BUILD)/host/src/html/dom.o $(BUILD)/host/src/html/form_values.o $(BUILD)/host/src/html/live_point.o $(BUILD)/host/src/html/tree_builder.o $(BUILD)/host/src/html/xml_entities.o $(BUILD)/host/src/css/invalidation.o
	$(CXX) $(BITS_FLAG) -o $@ $^ $(EXTRA_LDFLAGS)

-include $(PROBE_OBJ:.o=.d)

.PHONY: test-compliance test-url test-html test-css
test-compliance test-url test-html: $(BUILD)/compliance-probe
test-compliance test-css: $(BUILD)/brwsr
test-compliance test-url test-html test-css:
	python3 -B tests/compliance/run.py --build $(BUILD) $(@:test-%=%) $(COMPLIANCE_ARGS)

# Refresh crash revision header only when HEAD changes (including linked worktrees),
# avoiding unconditional relinks on no-op builds. An empty submodule directory never inherits parent HEAD.
crash_revision = $(shell if test -e $(1)/.git; then git -C $(1) rev-parse --verify HEAD 2>/dev/null || echo unknown; else echo unknown; fi)
crash_flags = -DBRWSR_REVISION=$(call crash_revision,.) -DBRWSR_RIVR_REVISION=$(call crash_revision,$(1))

CRASH_REV_HOST := $(BUILD)/gen/crash_revision.h
$(CRASH_REV_HOST): FORCE
	@mkdir -p $(dir $@)
	@printf '#define BRWSR_REVISION %s\n#define BRWSR_RIVR_REVISION %s\n' \
		"$(call crash_revision,.)" "$(call crash_revision,rivr)" > $@.tmp
	@cmp -s $@.tmp $@ && rm -f $@.tmp || mv $@.tmp $@

CRASH_REV_KRNL := $(BUILD)/krnl-gen/crash_revision.h
$(CRASH_REV_KRNL): FORCE
	@mkdir -p $(dir $@)
	@printf '#define BRWSR_REVISION %s\n#define BRWSR_RIVR_REVISION %s\n' \
		"$(call crash_revision,.)" "$(call crash_revision,krnl/rivr)" > $@.tmp
	@cmp -s $@.tmp $@ && rm -f $@.tmp || mv $@.tmp $@

$(BUILD)/host/src/platform/crash_report.o $(BUILD)/host/windows/crash_report.o: $(CRASH_REV_HOST)
$(BUILD)/host/src/platform/crash_report.o $(BUILD)/host/windows/crash_report.o: private HOST_CXXFLAGS += -I$(BUILD)/gen
$(KRNL_DIR)/src/platform/crash_report.o: $(CRASH_REV_KRNL)
$(KRNL_DIR)/src/platform/crash_report.o: private KRNL_APP_CXXFLAGS += -I$(BUILD)/krnl-gen

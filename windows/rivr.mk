# Windows x64 build of brwsr's embedded JavaScript engine and DSP JIT.
# Copyright (C) 2026 René Rebe <rene@exactco.de>
# SPDX-License-Identifier: GPL-2.0-only
CXX = x86_64-w64-mingw32-g++-posix
AR = x86_64-w64-mingw32-ar
OBJCOPY = x86_64-w64-mingw32-objcopy
OUT = $(BUILD)
VM = $(OUT)/generated/examples/vm
VM_SOURCES = jsjit.cc js_node_tier1.h vm_slab.h vm_regex_jit.h vm_jit.h
# JS throws use setjmp across generated frames. Use MinGW’s non-SEH jump
# path so longjmp does not ask the Windows unwinder to walk those frames.
WINDOWS_JIT_EXTRA_FLAGS ?=
ifeq ($(WINDOWS_JIT),0)
WINDOWS_VM_FLAGS := -DBRWSR_NO_NATIVE_JIT
else
WINDOWS_VM_FLAGS := -DRIVR_JS_WASM
WASM_LIB := $(OUT)/libwasmjit.a
endif
JIT_FLAGS = -O2 -g1 $(WINDOWS_JIT_EXTRA_FLAGS) -std=c++17 -fno-exceptions -fno-rtti -fno-threadsafe-statics \
            -DBRWSR_HAS_RIVR_JS -DRIVR_BACKEND_X86 $(WINDOWS_VM_FLAGS) -DRIVR_NO_DLOPEN -D__USE_MINGW_SETJMP_NON_SEH \
            -I$(OUT)/generated -Iwindows/rivr -Irivr/examples/vm -Isrc \
            -Ikrnl/include -Ikrnl/user -Ikrnl/lib -Irivr -Irivr/comp
JIT_OBJS = $(OUT)/js_engine.o $(OUT)/jit_dsp.o
WASM_OBJS = $(addprefix $(OUT)/wasm/,wasm_parse.o wasm_rt.o wasm_simd.o wasm_jit.o)

# MinGW emits a non-COMDAT TLS initializer for the inline Opt::globalEscapes
# variable in every translation unit. Only the initializer must be local.
$(OUT)/librivr.a: $(JIT_OBJS) $(OUT)/rivr/librivr-host.a $(WASM_LIB) $(OUT)/jit.o
	$(OBJCOPY) --localize-symbol=_ZTHN3Opt13globalEscapesE $(OUT)/rivr/librivr-host.a $@
	$(AR) rcs $@ $(JIT_OBJS) $(OUT)/jit.o
ifneq ($(WASM_LIB),)
	$(OBJCOPY) --localize-symbol=_ZTHN3Opt13globalEscapesE $(OUT)/libwasmjit.a $(OUT)/libwasmjit-local.a
	printf 'open %s\naddlib %s\nsave\nend\n' $@ $(OUT)/libwasmjit-local.a | $(AR) -M
endif

# Replace only the Windows archive's jit.o. Leave the submodule untouched.
$(OUT)/generated/jit.cc: rivr/codegen/jit.cc windows/rivr/jit.patch
	@mkdir -p $(dir $@)
	patch --fuzz=0 -o $@ $< < windows/rivr/jit.patch

$(OUT)/jit.o: $(OUT)/generated/jit.cc
	$(CXX) -O2 -g1 -std=c++17 -fno-exceptions -fno-rtti -fno-threadsafe-statics \
	    -DRIVR_BACKEND_X86 -Irivr/comp/msvc -Irivr -Irivr/comp -MMD -MP -c $< -o $@

-include $(OUT)/jit.d

$(addprefix $(VM)/,jsjit.cc vm_slab.h vm_regex_jit.h vm_jit.h) &: windows/rivr/embed.py windows/rivr/browser-js.patch $(addprefix rivr/examples/vm/,$(VM_SOURCES))
	@mkdir -p $(dir $@)
	python3 $< $(VM)/jsjit.cc

$(OUT)/js_engine.o: src/js/js_engine.cc windows/rivr.mk $(VM)/jsjit.cc
	@mkdir -p $(OUT)
	$(CXX) $(JIT_FLAGS) -MMD -MP -c $< -o $@

$(OUT)/jit_dsp.o: src/media/jit_dsp.cc windows/rivr.mk
	@mkdir -p $(OUT)
	$(CXX) $(JIT_FLAGS) -MMD -MP -c $< -o $@

.PHONY: FORCE
$(OUT)/rivr/librivr-host.a: FORCE
	$(MAKE) -C rivr BUILD=$(abspath $(OUT)/rivr) CXX=$(CXX) AR=$(AR) \
	    CXXFLAGS='-O2 -g1 -Icomp/msvc -D__USE_MINGW_SETJMP_NON_SEH' BACKENDS=x86 librivr-host

# Wasm needs the same MinGW allocation and stack adapters as embedded JS.
$(OUT)/wasm/%.o: rivr/examples/vm/wasm/%.cc $(VM)/jsjit.cc windows/rivr.mk
	@mkdir -p $(dir $@)
	$(CXX) -I$(VM) $(JIT_FLAGS) -Irivr/comp/msvc -MMD -MP -c $< -o $@

$(OUT)/libwasmjit.a: $(WASM_OBJS)
	$(AR) rcs $@ $^

-include $(JIT_OBJS:.o=.d) $(WASM_OBJS:.o=.d)

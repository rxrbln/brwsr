# Cross-build from the project root using make -f windows/Makefile.
# Copyright (C) 2026 René Rebe <rene@exactco.de>
# SPDX-License-Identifier: GPL-2.0-only
WINDOWS_JIT ?= 1
WINDOWS_DEPS := build/win
ifeq ($(WINDOWS_JIT),0)
BUILD := build/win-nojit
PACKAGE := brwsr-windows-x64-nojit
else
BUILD := build/win
PACKAGE := brwsr-windows-x64
endif
include windows/rivr.mk
# Reuse the browser source list, dependency files and compilation rule.
include Makefile
.DEFAULT_GOAL := windows

SDL ?= $(WINDOWS_DEPS)/SDL2-2.32.4/x86_64-w64-mingw32
OPENSSL ?= $(WINDOWS_DEPS)/mingw64
ANGLE ?= $(WINDOWS_DEPS)/angle
DIST := $(BUILD)/dist
RUNTIME_DLLS := $(DIST)/av_libglesv2.dll $(DIST)/SDL2.dll $(DIST)/libssl-3-x64.dll $(DIST)/libcrypto-3-x64.dll
HOST_CXXFLAGS := -O2 -g1 -std=c++20 -Wall -Wextra -fno-exceptions -fno-rtti -MMD -MP \
    -Isrc -Ikrnl/include -Ikrnl/user -Ikrnl/lib -I$(SDL)/include -I$(OPENSSL)/include \
    -DBRWSR_HAS_SDL2 -DSDL_MAIN_HANDLED -DBRWSR_HAS_OPENSSL
# Desktop OpenGL for SDL, ANGLE (EGL/GLES) for canvas contexts.
$(BUILD)/host/src/gfx/gl_renderer.o $(BUILD)/host/src/gfx/webgl.o: HOST_CXXFLAGS += -DBRWSR_HAS_GL
$(TEST_OBJ): HOST_CXXFLAGS += -DBRWSR_HAS_RIVR_JS -DBRWSR_HAS_GL $(WINDOWS_VM_FLAGS)
$(BUILD)/host/src/gfx/webgl.o $(TEST_OBJ): windows/Makefile

WIN_OBJ := $(CORE_OBJ) $(BUILD)/host/src/browser/async_host.o \
    $(BUILD)/host/src/js/origin_file.o $(BUILD)/host/src/js/web_storage.o \
    $(BUILD)/host/src/platform/platform_linux.o \
    $(BUILD)/host/windows/rivr_tls.o $(BUILD)/host/windows/crash_report.o
-include $(BUILD)/host/windows/rivr_tls.d $(BUILD)/host/windows/crash_report.d
WIN_LIBS := -static $(SDL)/lib/libSDL2.dll.a $(OPENSSL)/lib/libssl.dll.a \
    $(OPENSSL)/lib/libcrypto.dll.a -lws2_32 -lbcrypt -lopengl32
.PHONY: windows windows-tests package
windows: $(DIST)/brwsr.exe
windows-tests: $(DIST)/test_brwsr.exe
$(DIST)/brwsr.exe: $(MAIN_OBJ)
$(DIST)/test_brwsr.exe: $(TEST_OBJ)
$(DIST)/brwsr.exe $(DIST)/test_brwsr.exe: $(WIN_OBJ) $(BUILD)/librivr.a windows/Makefile | $(RUNTIME_DLLS)
	$(CXX) -Wl,--wrap=exit,--stack,8388608,-Map,$@.map -o $@.debug $(filter %.o %.a,$^) $(WIN_LIBS)
	$(OBJCOPY) --strip-all $@.debug $@

$(DIST)/av_libglesv2.dll: $(ANGLE)/av_libglesv2.dll
	mkdir -p $(DIST)
	cp $< $@

$(DIST)/SDL2.dll: $(SDL)/bin/SDL2.dll
	mkdir -p $(DIST)
	cp $< $@

$(DIST)/libssl-3-x64.dll $(DIST)/libcrypto-3-x64.dll: $(DIST)/%.dll: $(OPENSSL)/bin/%.dll
	mkdir -p $(DIST)
	cp $< $@

package: windows $(RUNTIME_DLLS)
	cp windows/webgl2.html windows/test-webgl2.cmd $(DIST)/
	cp $(ANGLE)/LICENSE $(DIST)/ANGLE-LICENSE.txt
	cp $(SDL)/../LICENSE.txt $(DIST)/SDL2-LICENSE.txt
	cp $(OPENSSL)/share/licenses/openssl/LICENSE $(DIST)/OpenSSL-LICENSE.txt
	rm -f $(DIST)/GPL-2.txt
	if [ -f LICENSE ]; then cp LICENSE $(DIST)/GPL-2.txt; elif [ -f /usr/share/common-licenses/GPL-2 ]; then cp /usr/share/common-licenses/GPL-2 $(DIST)/GPL-2.txt; fi
	cd $(DIST) && zip -q - brwsr.exe webgl2.html test-webgl2.cmd $(notdir $(RUNTIME_DLLS)) ANGLE-LICENSE.txt SDL2-LICENSE.txt OpenSSL-LICENSE.txt $$(test -f GPL-2.txt && echo GPL-2.txt) > ../$(PACKAGE).tmp
	mv $(BUILD)/$(PACKAGE).tmp $(BUILD)/$(PACKAGE).zip

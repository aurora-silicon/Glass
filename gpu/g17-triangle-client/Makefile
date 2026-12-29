# g17-triangle-client -- one J813 G17 render job through the real WDDM path.
#
#   make            arm64 client (build/g17-triangle-client-arm64.exe)
#   make check      arm64 build + machine/import-table audit (system DLLs only)
#   make host-test  offline checks on the macOS host -> build/result.json
#   make get-params-test
#                   --get-params against a mock KMD built from the KMD's code
#                   -> build/get-params-e2e/result.json (no private inputs)
#   make all-checks check + host-test + get-params-test
#
# Toolchain: llvm-mingw at $(TOOLCHAINS)/llvm-mingw like gpu/vkprobe. When it
# is absent the same CRT-free program is built with Homebrew LLVM (clang, lld,
# llvm-dlltool) and the mingw-w64 headers; the import libraries come from
# src/*.def either way, so the import table is identical.
#
# The bundle and the Linux RGBA are private local inputs, read in place and
# never copied into the repo.

REPO        ?= $(abspath $(CURDIR)/../..)
WDDM_CORE   := $(REPO)/drivers/AppleAgxWddm/core
KMD_UAPI    := $(WDDM_CORE)
UAT_CORE    := $(WDDM_CORE)
HK_PATCH    := $(REPO)/gpu/honeykrisp-port/patches/0014-winsys-d3dkmt.patch
BUILD       ?= build

ARTIFACTS   ?= /path/to/aurora-silicon/j813/j813-linux/artifacts/gpu
BUNDLE      ?= $(ARTIFACTS)/m5-25g76-graphics.bin
LINUX_RGBA  ?= $(ARTIFACTS)/m5-drm-application-triangle-20260912.rgba
LINUX_TREE  ?= /path/to/aurora-silicon/j813/j813-linux/linux
LINUX_UAPI_COMMIT ?= e50ba38

TOOLCHAINS  ?= $(HOME)/toolchains
LLVM_MINGW  ?= $(TOOLCHAINS)/llvm-mingw/bin
LLVM        ?= /opt/homebrew/opt/llvm/bin
MINGW_INCLUDE ?= /opt/homebrew/opt/mingw-w64/toolchain-x86_64/x86_64-w64-mingw32/include

ifneq ($(wildcard $(LLVM_MINGW)/aarch64-w64-mingw32-clang),)
TOOLCHAIN_KIND := llvm-mingw
CC_ARM64    := $(LLVM_MINGW)/aarch64-w64-mingw32-clang
ARM64_SYS   :=
DLLTOOL     := $(LLVM_MINGW)/llvm-dlltool
OBJDUMP     := $(LLVM_MINGW)/llvm-objdump
STRIP       := $(LLVM_MINGW)/llvm-strip
else
TOOLCHAIN_KIND := homebrew-llvm+mingw-w64-headers
CC_ARM64    := $(LLVM)/clang --target=aarch64-w64-windows-gnu -fuse-ld=lld
ARM64_SYS   := -nostdinc -isystem $(shell $(LLVM)/clang -print-resource-dir 2>/dev/null)/include \
               -isystem $(MINGW_INCLUDE)
DLLTOOL     := $(LLVM)/llvm-dlltool
OBJDUMP     := $(LLVM)/llvm-objdump
STRIP       := $(LLVM)/llvm-strip
endif

INCLUDES    := -Isrc -I$(WDDM_CORE) -I$(KMD_UAPI) -I$(UAT_CORE)
CORE_SRC    := src/g17tc_core.c src/g17tc_sha256.c src/g17tc_params.c $(WDDM_CORE)/agxw_agx3_bundle.c \
               $(WDDM_CORE)/agxw_contract.c $(WDDM_CORE)/agxw_profile.c $(WDDM_CORE)/agxw_agx3_params.c
HEADERS     := $(wildcard src/*.h) $(WDDM_CORE)/agxw_contract.h $(WDDM_CORE)/agxw_agx3_uapi.h \
               $(WDDM_CORE)/agxw_agx3_bundle.h $(KMD_UAPI)/kmd_uapi.h \
               $(WDDM_CORE)/agxw_agx3_params.h $(WDDM_CORE)/agxw_profile.h

# -std=c99 like gpu/vkprobe; no CRT: own entry point, own mem* (src/g17tc_rt.c).
ARM64_CFLAGS := -std=c99 -O2 -Wall -Wextra -ffreestanding -ffunction-sections -fdata-sections \
                -DUNICODE -D_UNICODE -D_WIN32_WINNT=0x0A00 $(ARM64_SYS) $(INCLUDES)
# --no-insert-timestamp: reproducible exe, so the hash a hardware package pins
# can be rebuilt from the same sources.
ARM64_LDFLAGS := -nostdlib -Wl,-e,g17tc_entry -Wl,--subsystem,console -Wl,--gc-sections \
                 -Wl,--no-insert-timestamp -L$(BUILD)/arm64 -lkernel32 -lshell32

EXE := $(BUILD)/g17-triangle-client-arm64.exe

all: $(EXE)

$(BUILD)/arm64/libkernel32.a: src/kernel32.def
	@mkdir -p $(BUILD)/arm64
	$(DLLTOOL) -m arm64 -d $< -l $@

$(BUILD)/arm64/libshell32.a: src/shell32.def
	@mkdir -p $(BUILD)/arm64
	$(DLLTOOL) -m arm64 -d $< -l $@

$(BUILD)/arm64/g17tc_rt.o: src/g17tc_rt.c
	@mkdir -p $(BUILD)/arm64
	$(CC_ARM64) $(ARM64_CFLAGS) -fno-builtin -c -o $@ $<

$(EXE): src/g17tc_win.c $(CORE_SRC) $(HEADERS) $(BUILD)/arm64/g17tc_rt.o \
        $(BUILD)/arm64/libkernel32.a $(BUILD)/arm64/libshell32.a
	$(CC_ARM64) $(ARM64_CFLAGS) -o $@ src/g17tc_win.c $(CORE_SRC) $(BUILD)/arm64/g17tc_rt.o $(ARM64_LDFLAGS)
	$(STRIP) $@
	@echo "built $@ with $(TOOLCHAIN_KIND)"

# Machine type and import table: only kernel32.dll and shell32.dll may appear.
# gdi32 (D3DKMT) and cfgmgr32 (PnP) are LoadLibrary-only; no CRT DLL at all.
check: $(EXE)
	@test -x "$(OBJDUMP)" || { echo "FAIL: llvm-objdump not executable: $(OBJDUMP)"; exit 1; }
	@echo "== $(EXE)"; file $(EXE)
	@$(OBJDUMP) -f $(EXE) | grep -q 'coff-arm64' || { echo "FAIL: not an arm64 PE"; exit 1; }
	@$(OBJDUMP) -p $(EXE) | grep -qE 'Subsystem[[:space:]]+0*3[[:space:]]' || { echo "FAIL: not a console (CUI) subsystem"; exit 1; }
	@$(OBJDUMP) -p $(EXE) | grep -q 'AddressOfEntryPoint' || { echo "FAIL: no entry point"; exit 1; }
	@$(OBJDUMP) -p $(EXE) | grep -i 'DLL Name' | sed 's/^/   /'
	@bad=$$($(OBJDUMP) -p $(EXE) | grep -i 'DLL Name' | awk '{print tolower($$3)}' | grep -vxE 'kernel32\.dll|shell32\.dll'); \
	  if [ -n "$$bad" ]; then echo "   FAIL: unexpected DLL import(s): $$bad"; exit 1; fi
	@if $(OBJDUMP) -p $(EXE) | grep -qiE 'libwinpthread|libgcc|libstdc\+\+|libc\+\+|libunwind|libssp|msvcrt|ucrtbase|api-ms-win-crt|vcruntime'; then \
	  echo "   FAIL: runtime DLL import"; exit 1; fi
	@if $(OBJDUMP) -p $(EXE) | grep -qiE 'gdi32\.dll|d3d1[12]\.dll|dxgi\.dll|vulkan-1\.dll|cfgmgr32\.dll'; then \
	  echo "   FAIL: static graphics/PnP DLL import (must be LoadLibrary-only)"; exit 1; fi
	@echo "g17-triangle-client: audit passed ($(TOOLCHAIN_KIND))"

# ---------------------------------------------------------------- host test

HOST_CC     ?= cc
HOST_CFLAGS := -std=c11 -O1 -g -Wall -Wextra $(INCLUDES) -Itest
HOST_DIR    := $(BUILD)/host
HOST_SRC    := test/host_test.c test/uapi_e50ba38.c test/kmt_layout.c $(CORE_SRC)

ifeq ($(TRANSLATE),1)
HOST_SRC    += $(WDDM_CORE)/agxw_agx3_translate.c
HOST_CFLAGS += -DG17TC_WITH_TRANSLATE
endif

# Honeykrisp's SDK-conformance-checked D3DKMT mirror, extracted from the patch.
$(HOST_DIR)/hk/agx_d3dkmt.h: $(HK_PATCH)
	@mkdir -p $(HOST_DIR)/hk
	@awk '/^diff --git a\/src\/asahi\/lib\/agx_d3dkmt.h /{f=1;next} /^diff --git/{f=0} f' $< \
	  | sed -n '/^@@/,$$p' | grep '^+' | sed 's/^+//' > $@
	@test -s $@ || { echo "FAIL: could not extract agx_d3dkmt.h"; exit 1; }

# The Linux uapi header at the commit agxw_agx3_uapi.h was printed from.
$(HOST_DIR)/linux-uapi/stamp:
	@mkdir -p $(HOST_DIR)/linux-uapi
	@cp test/shim/drm.h $(HOST_DIR)/linux-uapi/drm.h
	@if git -C $(LINUX_TREE) show $(LINUX_UAPI_COMMIT):include/uapi/drm/asahi_drm.h \
	      > $(HOST_DIR)/linux-uapi/asahi_drm.h 2>/dev/null && test -s $(HOST_DIR)/linux-uapi/asahi_drm.h; then \
	  echo "-I$(HOST_DIR)/linux-uapi" > $@; \
	else rm -f $(HOST_DIR)/linux-uapi/asahi_drm.h; echo "-DG17TC_NO_LINUX_UAPI" > $@; \
	  echo "note: $(LINUX_TREE)@$(LINUX_UAPI_COMMIT) unavailable; Linux uapi checks will be skipped"; fi

$(HOST_DIR)/host_test: $(HOST_SRC) $(HEADERS) test/uapi_e50ba38.h $(HOST_DIR)/hk/agx_d3dkmt.h $(HOST_DIR)/linux-uapi/stamp
	$(HOST_CC) $(HOST_CFLAGS) -I$(HOST_DIR)/hk $$(cat $(HOST_DIR)/linux-uapi/stamp) -o $@ $(HOST_SRC)

host-test: $(HOST_DIR)/host_test
	@test -r "$(BUNDLE)" || { echo "FAIL: bundle not readable: $(BUNDLE)"; exit 1; }
	@test -r "$(LINUX_RGBA)" || { echo "FAIL: Linux RGBA not readable: $(LINUX_RGBA)"; exit 1; }
	$(HOST_DIR)/host_test --bundle "$(BUNDLE)" --rgba "$(LINUX_RGBA)" --out $(BUILD)/result.json

# --get-params end to end against a mock KMD: the identity and the 616 bytes
# come from the KMD's own code (agxw_g17_params_build on the J813 record that
# integration/agx-wddm-g17-params/run.py selects), the escape is answered like
# AgxwEscape. BOOT_TRACE (optional, read in place) adds the params expected for
# the identity words a J813 boot measured.
PARAMS_SUITE ?= $(REPO)/integration/agx-wddm-g17-params
BOOT_TRACE  ?= /path/to/worktree/aura-internal/build/windows-hardware/gpu-g17-render-01/run-37-boot103-scrub-attempt/run-01/boot-trace.json
PYTHON      ?= python3
GP_OUT      := $(BUILD)/get-params-e2e

$(HOST_DIR)/get_params_mock: test/get_params_mock.c test/kmt_layout.c $(CORE_SRC) $(HEADERS) test/uapi_e50ba38.h \
                             $(HOST_DIR)/hk/agx_d3dkmt.h
	$(HOST_CC) $(HOST_CFLAGS) -I$(HOST_DIR)/hk -o $@ test/get_params_mock.c test/kmt_layout.c $(CORE_SRC)

get-params-test: $(HOST_DIR)/get_params_mock
	$(PYTHON) test/get_params_e2e.py --mock $(HOST_DIR)/get_params_mock --suite "$(PARAMS_SUITE)" \
	  --expected test/get_params_expected.json --out $(GP_OUT) \
	  $(if $(wildcard $(BOOT_TRACE)),--boot-trace "$(BOOT_TRACE)",)

all-checks: check host-test get-params-test

clean:
	rm -rf $(BUILD)

.PHONY: all check host-test get-params-test all-checks clean

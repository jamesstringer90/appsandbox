CXX := clang++
BUILD_DIR ?= build/linux
GPU_INPUTS_ROOT ?= $(abspath ../../.build/gpu-build-inputs)
WDK_INCLUDE_ROOT ?= $(GPU_INPUTS_ROOT)/linux-headers
DXC_SOURCE_DIR ?= $(GPU_INPUTS_ROOT)/dxc-src
DXC_BUILD_DIR ?= $(GPU_INPUTS_ROOT)/dxc-build
DXC_INCLUDE_DIR ?= $(DXC_SOURCE_DIR)/include
DXC_BIN ?= $(DXC_BUILD_DIR)/bin/dxc
DXC_LIBRARY ?= $(DXC_BUILD_DIR)/lib/libdxcompiler.so
DXC_BUILD_JOBS ?= $(shell nproc)
DXC_SOURCE_REVISION := $(shell python3 linux-build.py dxc-revision)
DXC_REPOSITORY := $(shell python3 linux-build.py dxc-repository)
DIRECTX_SYSTEM_INCLUDE ?= /usr/include/directx
DXG_SOURCE_DIR := $(BUILD_DIR)/libdxg
DRIVER_DIR ?= /usr/lib/wsl/drivers/asbmetal.inf_arm64_development

VENDOR := ../../vendor
DIRECTX := $(VENDOR)/microsoft-DirectX-Headers/include
CPPFLAGS += -DASB_REQUIRE_WDK_DDI_0118 -isystem $(DIRECTX)/wsl/stubs \
            -isystem $(DIRECTX)/directx -isystem $(DIRECTX_SYSTEM_INCLUDE) \
            -isystem $(WDK_INCLUDE_ROOT) -isystem $(WDK_INCLUDE_ROOT)/um \
            -isystem $(WDK_INCLUDE_ROOT)/shared -isystem $(DXC_INCLUDE_DIR) \
            -I../transport -I../ivshmem -I$(BUILD_DIR)
CXXFLAGS += -std=c++20 -O2 -fPIC -fvisibility=hidden -fms-extensions -fdeclspec -pthread -MMD -MP
LDLIBS += -L$(BUILD_DIR) -ldxcore -lcrypto -ldl -pthread

SOURCES := $(shell python3 linux-build.py sources)
ifeq ($(strip $(SOURCES)),)
$(error Could not determine the shared GPU driver sources)
endif
OBJECTS := $(addprefix $(BUILD_DIR)/,$(notdir $(SOURCES:.cpp=.o)))

.PHONY: all install clean build-dxc restore-headers
.DEFAULT_GOAL := all
.DELETE_ON_ERROR:
all: $(BUILD_DIR)/asb_umd12.so $(BUILD_DIR)/libdxcompiler.so

restore-headers:
	python3 linux-build.py restore-headers "$(GPU_INPUTS_ROOT)" "$(WDK_INCLUDE_ROOT)"

$(WDK_INCLUDE_ROOT)/.packages.json: | restore-headers
	@test -f "$@"

build-dxc:
	@if [ ! -d "$(DXC_SOURCE_DIR)/.git" ]; then \
	    mkdir -p "$(DXC_SOURCE_DIR)"; \
	    git -C "$(DXC_SOURCE_DIR)" init; \
	    git -C "$(DXC_SOURCE_DIR)" remote add origin "$(DXC_REPOSITORY)"; \
	    git -C "$(DXC_SOURCE_DIR)" fetch --depth 1 origin "$(DXC_SOURCE_REVISION)"; \
	    git -C "$(DXC_SOURCE_DIR)" switch --detach FETCH_HEAD; \
	fi
	@test -z "$$(git -C "$(DXC_SOURCE_DIR)" status --porcelain --untracked-files=no)"
	@test "$$(git -C "$(DXC_SOURCE_DIR)" rev-parse HEAD)" = "$(DXC_SOURCE_REVISION)"
	git -C "$(DXC_SOURCE_DIR)" submodule update --init external/DirectX-Headers external/SPIRV-Headers external/SPIRV-Tools
	cmake -S "$(DXC_SOURCE_DIR)" -B "$(DXC_BUILD_DIR)" -G Ninja \
	    -C "$(DXC_SOURCE_DIR)/cmake/caches/PredefinedParams.cmake" \
	    -DCMAKE_BUILD_TYPE=Release -DCMAKE_C_COMPILER=clang-21 -DCMAKE_CXX_COMPILER=clang++-21 \
	    -DCMAKE_CXX_FLAGS=-fno-sized-deallocation -DSPIRV_BUILD_TESTS=OFF \
	    -DLLVM_INCLUDE_TESTS=OFF -DHLSL_INCLUDE_TESTS=OFF -DLLVM_INCLUDE_E2E_TESTS=OFF -DLLVM_ENABLE_ASSERTIONS=OFF
	cmake --build "$(DXC_BUILD_DIR)" --target dxcompiler dxc -j "$(DXC_BUILD_JOBS)"

$(BUILD_DIR):
	mkdir -p $@

$(BUILD_DIR)/gdeflate-shader.h: $(VENDOR)/microsoft-gdeflate/GDeflate.hlsl $(VENDOR)/microsoft-gdeflate/tilestream.hlsl $(DXC_BIN) | $(BUILD_DIR)
	$(DXC_BIN) -T cs_6_0 -E CSMain -O3 -WX -DUSE_WAVE_INTRINSICS -DSIMD_WIDTH=32 -Fh "$@" -Vn asbGDeflateShader -Fo "$(BUILD_DIR)/gdeflate.dxil" "$<"

SHADER_CACHE_INPUTS := shader-ingress.cpp shader-ingress.h dxil-query-instrumentation.cpp \
                       dxil-query-instrumentation.h ../transport/device-protocol.h $(DXC_LIBRARY)

$(BUILD_DIR)/shader-cache-identity.h: $(SHADER_CACHE_INPUTS) | $(BUILD_DIR)
	@printf '#define ASB_SHADER_CACHE_IDENTITY "%s"\n' "$$(sha256sum $(SHADER_CACHE_INPUTS) | awk '{printf "%s", $$1}')" > "$@"

$(BUILD_DIR)/shader-ingress.o: $(BUILD_DIR)/shader-cache-identity.h

$(BUILD_DIR)/ddi-meta-command.o: $(BUILD_DIR)/gdeflate-shader.h

$(OBJECTS): $(WDK_INCLUDE_ROOT)/.packages.json Makefile build-inputs.json asb_umd12.vcxproj linux-build.py | restore-headers

$(BUILD_DIR)/%.o: %.cpp | $(BUILD_DIR)
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) -c "$<" -o "$@"

$(BUILD_DIR)/command-stream.o: ../transport/command-stream.cpp | $(BUILD_DIR)
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) -c ../transport/command-stream.cpp -o "$@"

$(DXG_SOURCE_DIR)/src/d3dkmt-wsl.cpp: linux-build.py build-inputs.json linux-dxg.patch | $(BUILD_DIR)
	python3 linux-build.py restore-dxg "$(GPU_INPUTS_ROOT)" "$(DXG_SOURCE_DIR)"

$(BUILD_DIR)/d3dkmt-wsl.o: $(DXG_SOURCE_DIR)/src/d3dkmt-wsl.cpp Makefile
	$(CXX) $(CXXFLAGS) -isystem /usr/include/wsl/stubs -isystem $(DIRECTX_SYSTEM_INCLUDE) \
	    -isystem $(DXG_SOURCE_DIR)/include -I../linux/asb_drm $(shell pkg-config --cflags libdrm) -c "$<" -o "$@"

$(BUILD_DIR)/linux-dxcore.o: $(WDK_INCLUDE_ROOT)/.packages.json Makefile

$(BUILD_DIR)/libdxcore.so: $(BUILD_DIR)/linux-dxcore.o $(BUILD_DIR)/d3dkmt-wsl.o
	$(CXX) -shared -Wl,-z,defs,-soname,libdxcore.so $(LDFLAGS) -o "$@" $^ -ldrm -pthread
	objcopy --add-section .license.libdxg=$(DXG_SOURCE_DIR)/LICENSE "$@"

$(BUILD_DIR)/asb_umd12.so: $(OBJECTS) $(BUILD_DIR)/libdxcore.so
	$(CXX) -shared -Wl,-z,defs $(LDFLAGS) -o "$@" $(OBJECTS) $(LDLIBS)

$(BUILD_DIR)/libdxcompiler.so: $(DXC_LIBRARY) | $(BUILD_DIR)
	@symbols=$$(nm -D --undefined-only "$<") || exit 1; \
	    if printf '%s\n' "$$symbols" | grep -Eq '(_ZdlPvm|_ZdaPvm)(@|$$)'; then \
	        printf '%s\n' 'DXC must be built without sized deallocation (make build-dxc).' >&2; exit 1; \
	    fi
	install -m 0755 "$<" "$@"

install: all
	install -d "$(DESTDIR)$(DRIVER_DIR)"
	install -m 0755 "$(BUILD_DIR)/asb_umd12.so" "$(BUILD_DIR)/libdxcompiler.so" "$(BUILD_DIR)/libdxcore.so" "$(DESTDIR)$(DRIVER_DIR)/"
	python3 linux-build.py stamp "$(DESTDIR)$(DRIVER_DIR)" "$(WDK_INCLUDE_ROOT)" "$(DXC_SOURCE_DIR)"

clean:
	rm -rf "$(BUILD_DIR)"

-include $(OBJECTS:.o=.d) $(BUILD_DIR)/d3dkmt-wsl.d $(BUILD_DIR)/linux-dxcore.d

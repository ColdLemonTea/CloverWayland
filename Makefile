ifeq ($(origin CXX),default)
CXX := clang++
endif
ifeq ($(origin CC),default)
CC := clang
endif
WAYLAND_SCANNER ?= wayland-scanner

CLOVERCORE_REF ?= febaa549a3421434eea6aa54661acdbf83a14f2d
CLOVERNT_SDK_CACHE ?= $(HOME)/.cache/clovernt-sdk/$(CLOVERCORE_REF)
CLOVERNT_SDK_INCLUDE ?= $(CLOVERNT_SDK_CACHE)/include

LIBCXX_VERSION ?= v22.1.8
LIBCXX_VER_NUM := $(patsubst v%,%,$(LIBCXX_VERSION))
LIBCXX_ROOT ?= $(HOME)/.cache/libcxx-build/$(LIBCXX_VERSION)-x64-__Cr

CLOVERCORE_SO ?= $(HOME)/.local/opt/clovernt/plugins/CloverCore/CloverCore.so
INSTALL_DIR ?= $(HOME)/.local/opt/clovernt/plugins/CloverWayland

BUILD_DIR := build
GEN_DIR   := $(BUILD_DIR)/generated
OBJ_DIR   := $(BUILD_DIR)/obj

TARGET := $(BUILD_DIR)/CloverWayland.so
TEST_BIN := $(BUILD_DIR)/test_bridge

PROTO_XML_EXT := protocol/ext-data-control-v1.xml
PROTO_XML_WLR := protocol/wlr-data-control-unstable-v1.xml

PROTO_HDR_EXT := $(GEN_DIR)/ext-data-control-v1-client-protocol.h
PROTO_SRC_EXT := $(GEN_DIR)/ext-data-control-v1-client-protocol.c
PROTO_HDR_WLR := $(GEN_DIR)/wlr-data-control-unstable-v1-client-protocol.h
PROTO_SRC_WLR := $(GEN_DIR)/wlr-data-control-unstable-v1-client-protocol.c

PROTO_HDRS := $(PROTO_HDR_EXT) $(PROTO_HDR_WLR)
PROTO_OBJS := $(OBJ_DIR)/ext-data-control-v1-client-protocol.o \
              $(OBJ_DIR)/wlr-data-control-unstable-v1-client-protocol.o

COMMON_CXX_SRCS := src/formats.cpp \
                   src/wayland_data_control.cpp \
                   src/x11_client.cpp \
                   src/clipboard_bridge.cpp

PLUGIN_CXX_SRCS := $(COMMON_CXX_SRCS) \
                   src/x11_hooks.cpp \
                   src/main.cpp

COMMON_OBJS := $(patsubst src/%.cpp,$(OBJ_DIR)/%.o,$(COMMON_CXX_SRCS))
PLUGIN_OBJS := $(patsubst src/%.cpp,$(OBJ_DIR)/%.o,$(PLUGIN_CXX_SRCS))

SDK_STAMP    := $(CLOVERNT_SDK_INCLUDE)/CloverNT/API/Plugin/PluginBase.hpp
LIBCXX_STAMP := $(LIBCXX_ROOT)/include/c++/v1/__config

CFLAGS := -std=c11 -O2 -Wall -Wextra -fPIC -fvisibility=hidden -I$(GEN_DIR)

CXXFLAGS := -std=c++23 -O2 -Wall -Wextra -Wpedantic \
            -fPIC -fvisibility=hidden -fvisibility-inlines-hidden \
            -nostdinc++ -isystem $(LIBCXX_ROOT)/include/c++/v1 \
            -D_LIBCPP_NO_AUTO_LINK -D_LIBCPP_DISABLE_VISIBILITY_ANNOTATIONS \
            -DCloverNT_SYSTEM_LINUX -DCloverNT_ARCH_X64 -DCloverNT_SYSTEM_POSIX \
            -isystem $(CLOVERNT_SDK_INCLUDE) -I$(GEN_DIR) -Isrc $(EXTRA_CXXFLAGS)

LDFLAGS := -shared -nostdlib++ \
           -Wl,--exclude-libs,ALL \
           -Wl,--allow-shlib-undefined \
           -Wl,-soname,CloverWayland.so

TEST_LDFLAGS := -nostdlib++ -Wl,--exclude-libs,ALL

LIBS := $(LIBCXX_ROOT)/lib/Release/libc++.a \
        $(LIBCXX_ROOT)/lib/Release/libc++abi.a \
        -lX11 -lwayland-client -lpthread -ldl -lm

.PHONY: all clean test verify-elf verify-abi install fetch-deps

all: $(TARGET)

fetch-deps: $(SDK_STAMP) $(LIBCXX_STAMP)

$(SDK_STAMP):
	@echo "Fetching CloverCore headers ($(CLOVERCORE_REF)) into $(CLOVERNT_SDK_CACHE)..."
	@mkdir -p "$(CLOVERNT_SDK_CACHE)"
	@curl -fsSL "https://github.com/CloverNT/CloverCore/archive/$(CLOVERCORE_REF).tar.gz" \
		| tar -xz --strip-components=1 -C "$(CLOVERNT_SDK_CACHE)" \
			--wildcards "*/include/CloverNT/API" "*/include/CloverNT/Nt"

$(LIBCXX_STAMP):
	@echo "Fetching CloverNT __Cr libc++ ($(LIBCXX_VERSION)) into $(LIBCXX_ROOT)..."
	@mkdir -p "$(LIBCXX_ROOT)"
	@curl -fsSL "https://github.com/CloverNT/libcxx-build/releases/download/$(LIBCXX_VERSION)/libcxx-$(LIBCXX_VER_NUM)-linux-x64-__Cr.tar.gz" \
		| tar -xz -C "$(LIBCXX_ROOT)"

$(GEN_DIR) $(OBJ_DIR):
	@mkdir -p $@

$(PROTO_HDR_EXT): $(PROTO_XML_EXT) | $(GEN_DIR)
	$(WAYLAND_SCANNER) client-header $< $@

$(PROTO_SRC_EXT): $(PROTO_XML_EXT) | $(GEN_DIR)
	$(WAYLAND_SCANNER) private-code $< $@

$(PROTO_HDR_WLR): $(PROTO_XML_WLR) | $(GEN_DIR)
	$(WAYLAND_SCANNER) client-header $< $@

$(PROTO_SRC_WLR): $(PROTO_XML_WLR) | $(GEN_DIR)
	$(WAYLAND_SCANNER) private-code $< $@

$(OBJ_DIR)/%-client-protocol.o: $(GEN_DIR)/%-client-protocol.c $(PROTO_HDRS) | $(OBJ_DIR)
	$(CC) $(CFLAGS) -c $< -o $@

$(OBJ_DIR)/%.o: src/%.cpp $(PROTO_HDRS) $(SDK_STAMP) $(LIBCXX_STAMP) | $(OBJ_DIR)
	$(CXX) $(CXXFLAGS) -c $< -o $@

$(TARGET): $(PLUGIN_OBJS) $(PROTO_OBJS)
	$(CXX) $(LDFLAGS) $^ $(LIBS) -o $@

$(TEST_BIN): tests/test_bridge.cpp $(COMMON_OBJS) $(PROTO_OBJS) $(LIBCXX_STAMP) | $(OBJ_DIR)
	$(CXX) $(CXXFLAGS) $(TEST_LDFLAGS) $< $(COMMON_OBJS) $(PROTO_OBJS) $(LIBS) -o $@

test: $(TEST_BIN)
	./$(TEST_BIN)

verify-elf: $(TARGET)
	@python3 -c 'import re, subprocess; \
plugin = "$(TARGET)"; \
exp = {l.split()[-1] for l in subprocess.check_output(["nm", "-D", "--defined-only", plugin], text=True).splitlines() if l.strip()}; \
assert "clovernt_plugin_load" in exp, f"Missing clovernt_plugin_load: {sorted(exp)}"; \
allowed_exp = {"clovernt_plugin_load", "_ZTIN8CloverNT14ErrorExceptionE", "_ZTSN8CloverNT14ErrorExceptionE"}; \
unexpected_exp = exp - allowed_exp; \
assert not unexpected_exp, f"Unexpected exported symbols: {sorted(unexpected_exp)}"; \
dyn = subprocess.check_output(["readelf", "-d", plugin], text=True); \
needed = set(re.findall(r"\(NEEDED\).*?\[([^\]]+)\]", dyn)); \
allowed = {"libX11.so.6", "libwayland-client.so.0", "libm.so.6", "libgcc_s.so.1", "libc.so.6", "ld-linux-x86-64.so.2"}; \
unexpected = needed - allowed; \
assert not unexpected, f"Unexpected DT_NEEDED libraries: {sorted(unexpected)}"; \
print("Plugin exports:", sorted(exp)); \
print("Plugin DT_NEEDED:", sorted(needed)); \
print("ELF verification PASSED")'

verify-abi: verify-elf
	@python3 -c 'import subprocess; \
core = "$(CLOVERCORE_SO)"; \
plugin = "$(TARGET)"; \
core_defs = {l.split()[-1] for l in subprocess.check_output(["nm", "-D", "--defined-only", core], text=True).splitlines() if l.strip()}; \
undefs = [l.split()[-1] for l in subprocess.check_output(["nm", "-D", "-u", plugin], text=True).splitlines() if l.strip()]; \
clover_undefs = [s for s in undefs if "CloverNT" in s]; \
missing = [s for s in clover_undefs if s not in core_defs]; \
print(f"CloverNT undefined symbols checked: {len(clover_undefs)}, missing: {len(missing)}"); \
assert not missing, "Missing CloverNT symbols in CloverCore.so:\n" + "\n".join(missing); \
print("ABI verification PASSED (100% CloverNT symbol match against CloverCore.so)")'

install: $(TARGET) verify-abi
	install -d "$(INSTALL_DIR)"
	install -m 0644 clover.json "$(INSTALL_DIR)/clover.json"
	install -m 0644 ui/renderer.js "$(INSTALL_DIR)/renderer.js"
	install -m 0755 $(TARGET) "$(INSTALL_DIR)/CloverWayland.so"

clean:
	rm -rf $(BUILD_DIR)

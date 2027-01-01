cmake_minimum_required(VERSION 3.24)
project(CloverWayland VERSION 0.1.0 LANGUAGES C CXX)

if(NOT UNIX OR APPLE)
    message(FATAL_ERROR "CloverWayland only supports Linux x86_64")
endif()

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_POSITION_INDEPENDENT_CODE ON)

set(CLOVERCORE_REF "febaa549a3421434eea6aa54661acdbf83a14f2d" CACHE STRING "CloverCore commit for matching ABI headers")
set(LIBCXX_ROOT "$ENV{HOME}/.cache/libcxx-build/v22.1.8-x64-__Cr" CACHE PATH "Path to CloverNT __Cr libc++ bundle")
set(CLOVERNT_SDK_INCLUDE "$ENV{HOME}/.cache/clovernt-sdk/${CLOVERCORE_REF}/include" CACHE PATH "Path to CloverCore API headers")

find_program(WAYLAND_SCANNER wayland-scanner REQUIRED)
find_package(PkgConfig REQUIRED)
pkg_check_modules(X11 REQUIRED IMPORTED_TARGET x11)
pkg_check_modules(WAYLAND_CLIENT REQUIRED IMPORTED_TARGET wayland-client)

set(GEN_DIR "${CMAKE_CURRENT_BINARY_DIR}/generated")
file(MAKE_DIRECTORY "${GEN_DIR}")

function(generate_wl_protocol name xml)
    set(hdr "${GEN_DIR}/${name}-client-protocol.h")
    set(src "${GEN_DIR}/${name}-client-protocol.c")
    add_custom_command(
        OUTPUT "${hdr}"
        COMMAND "${WAYLAND_SCANNER}" client-header "${xml}" "${hdr}"
        DEPENDS "${xml}"
    )
    add_custom_command(
        OUTPUT "${src}"
        COMMAND "${WAYLAND_SCANNER}" private-code "${xml}" "${src}"
        DEPENDS "${xml}"
    )
endfunction()

generate_wl_protocol(ext-data-control-v1 "${CMAKE_CURRENT_SOURCE_DIR}/protocol/ext-data-control-v1.xml")
generate_wl_protocol(wlr-data-control-unstable-v1 "${CMAKE_CURRENT_SOURCE_DIR}/protocol/wlr-data-control-unstable-v1.xml")

add_library(CloverWayland SHARED
    src/formats.cpp
    src/wayland_data_control.cpp
    src/x11_client.cpp
    src/clipboard_bridge.cpp
    src/x11_hooks.cpp
    src/main.cpp
    "${GEN_DIR}/ext-data-control-v1-client-protocol.h"
    "${GEN_DIR}/ext-data-control-v1-client-protocol.c"
    "${GEN_DIR}/wlr-data-control-unstable-v1-client-protocol.h"
    "${GEN_DIR}/wlr-data-control-unstable-v1-client-protocol.c"
)

set_target_properties(CloverWayland PROPERTIES
    PREFIX ""
    C_VISIBILITY_PRESET hidden
    CXX_VISIBILITY_PRESET hidden
    VISIBILITY_INLINES_HIDDEN ON
)

target_include_directories(CloverWayland SYSTEM PRIVATE
    "${CLOVERNT_SDK_INCLUDE}"
)

target_include_directories(CloverWayland PRIVATE
    "${GEN_DIR}"
    "${CMAKE_CURRENT_SOURCE_DIR}/src"
)

target_compile_options(CloverWayland PRIVATE
    $<$<COMPILE_LANGUAGE:CXX>:-Wall>
    $<$<COMPILE_LANGUAGE:CXX>:-Wextra>
    $<$<COMPILE_LANGUAGE:CXX>:-Wpedantic>
    $<$<COMPILE_LANGUAGE:CXX>:-nostdinc++>
    "$<$<COMPILE_LANGUAGE:CXX>:-isystem;${LIBCXX_ROOT}/include/c++/v1>"
)

target_compile_definitions(CloverWayland PRIVATE
    $<$<COMPILE_LANGUAGE:CXX>:_LIBCPP_NO_AUTO_LINK _LIBCPP_DISABLE_VISIBILITY_ANNOTATIONS>
    CloverNT_SYSTEM_LINUX
    CloverNT_ARCH_X64
    CloverNT_SYSTEM_POSIX
)

target_link_options(CloverWayland PRIVATE
    -nostdlib++
    -Wl,--exclude-libs,ALL
    -Wl,--allow-shlib-undefined
)

target_link_libraries(CloverWayland PRIVATE
    "${LIBCXX_ROOT}/lib/Release/libc++.a"
    "${LIBCXX_ROOT}/lib/Release/libc++abi.a"
    PkgConfig::X11
    PkgConfig::WAYLAND_CLIENT
    pthread
    dl
    m
)

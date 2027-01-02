# ~~~
# Add linkage to the GNU microhttpd library
#
# Requires that the package is installed in system locations found by
# cmake. This is done using system package managers in Linux, vcpkg
# on Windows, Homebrew on MacOS and
# https://android.googlesource.com/platform/external/libmicrohttpd/
# on Android.
#
# Exports: ocpn::microhttpd transitive link target
#
# License:      GPLv3+
# Copyright (c) 2023 Alec Leamas
# ~~~

# This program is free software; you can redistribute it and/or modify
# it under the terms of the GNU General Public License as published by
# the Free Software Foundation; either version 3 of the License, or
# (at your option) any later version.
cmake_minimum_required(VERSION 3.10.0)

if (TARGET ocpn::microhttpd)
    return ()
endif ()
include(ExternalProject)
add_library(_MICROHTTPD_IF INTERFACE)
add_library(ocpn::microhttpd ALIAS _MICROHTTPD_IF)
find_path(_MICROHTTPD_HDRS microhttpd.h)
find_library(_MICROHTTPD_LIB microhttpd)
if (_MICROHTTPD_HDRS AND _MICROHTTPD_LIB)
    target_link_libraries(_MICROHTTPD_IF INTERFACE ${_MICROHTTPD_LIB})
    target_include_directories(_MICROHTTPD_IF INTERFACE ${_MICROHTTPD_HDRS})
    return ()
endif ()

set(src_url "https://ftp.gnu.org/gnu/libmicrohttpd/libmicrohttpd-1.0.11.tar.gz")
set(url_hash "MD5=bd811a87d8435f92d54306a78323a248")
set(MICROHTTPD_INSTALL_DIR "${CMAKE_BINARY_DIR}/externals/microhttpd")
string(CONCAT MICROHTTPD_LIBRARY
    "${MICROHTTPD_INSTALL_DIR}/lib/${CMAKE_STATIC_LIBRARY_PREFIX}microhttpd"
    "${CMAKE_STATIC_LIBRARY_SUFFIX}"
)
set(MICROHTTPD_CONFIGURE_ARGS "")
list(GET OCPN_TARGET_TUPLE 0 _target)
message(STATUS "_target: ${_target}")
if ("${_target}" STREQUAL "Android-armhf")
    set(ANDROID_NDK "${tool_base}")
    set(ANDROID_API "${CMAKE_SYSTEM_VERSION}")
    set(ANDROID_TRIPLE "armv7a-linux-androideabi")
    set(ANDROID_TOOLCHAIN "${ANDROID_NDK}/bin")
    set(ANDROID_CC "${ANDROID_TOOLCHAIN}/${ANDROID_TRIPLE}${ANDROID_API}-clang")
    set(ANDROID_AR "${ANDROID_TOOLCHAIN}/llvm-ar")
    set(ANDROID_RANLIB "${ANDROID_TOOLCHAIN}/llvm-ranlib")
    set(ANDROID_STRIP "${ANDROID_TOOLCHAIN}/llvm-strip")
    set(MICROHTTPD_CONFIGURE_ARGS --host=arm-linux-androideabi)
    set(MICROHTTPD_ENV
        "CC=${ANDROID_CC}"
        "AR=${ANDROID_AR}"
        "RANLIB=${ANDROID_RANLIB}"
        "STRIP=${ANDROID_STRIP}"
        "CFLAGS=-fPIC"
        "LDFLAGS="
    )
else ()
    set(MICROHTTPD_ARCH_FLAGS "")
    foreach(arch IN LISTS CMAKE_OSX_ARCHITECTURES)
        string(APPEND MICROHTTPD_ARCH_FLAGS " -arch ${arch}")
    endforeach()
    set(MICROHTTPD_ENV
        "CC=${CMAKE_C_COMPILER}"
        "CFLAGS=${MICROHTTPD_ARCH_FLAGS}"
        "LDFLAGS=${MICROHTTPD_ARCH_FLAGS}"
    )
endif ()

ExternalProject_Add(microhttpd_external
    URL                 "${src_url}"
    URL_HASH            "${url_hash}"
    DOWNLOAD_NO_PROGRESS TRUE
    PREFIX              "${CMAKE_BINARY_DIR}/externals/microhttpd_build"
    INSTALL_DIR         "${MICROHTTPD_INSTALL_DIR}"
    CONFIGURE_COMMAND
        ${CMAKE_COMMAND} -E env
        ${MICROHTTPD_ENV}
        <SOURCE_DIR>/configure
        --prefix=<INSTALL_DIR>
        --disable-shared
        --enable-static
        --disable-doc
        --disable-examples
        --disable-tools
        ${MICROHTTPD_CONFIGURE_ARGS}
    BUILD_COMMAND make
    INSTALL_COMMAND make install
    BUILD_BYPRODUCTS "${MICROHTTPD_LIBRARY}"
)

add_dependencies(_MICROHTTPD_IF microhttpd_external)
target_include_directories(_MICROHTTPD_IF SYSTEM INTERFACE
    "${MICROHTTPD_INSTALL_DIR}/include"
)
target_link_libraries(_MICROHTTPD_IF INTERFACE "${MICROHTTPD_LIBRARY}")

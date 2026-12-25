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

add_library(_MICROHTTPD_IF INTERFACE)
add_library(ocpn::microhttpd ALIAS _MICROHTTPD_IF)

find_path(_MICROHTTPD_HDRS microhttpd.h REQUIRED)
find_library(_MICROHTTPD_LIB microhttpd REQUIRED)

target_link_libraries(_MICROHTTPD_IF INTERFACE ${_MICROHTTPD_LIB})
target_include_directories(_MICROHTTPD_IF INTERFACE ${_MICROHTTPD_HDRS})

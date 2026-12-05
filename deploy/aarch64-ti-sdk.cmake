# SPDX-License-Identifier: Apache-2.0
# CMake toolchain: cross-compile for SK-TDA4VM with the official TI SDK
# (Processor SDK Linux Edge AI 11.00.00.08, installed at /opt/ti-sdk).
# Compiler: aarch64-oe-linux-gcc 13.3 (same compiler that built the board's kernel/rootfs)
# Sysroot:  /opt/ti-sdk/linux-devkit/sysroots/aarch64-oe-linux (glibc 2.39, BlueZ, D-Bus, GLib, libsystemd, libsocketcan)
#
# Usage: cmake -S . -B build -DCMAKE_TOOLCHAIN_FILE=deploy/aarch64-ti-sdk.cmake
# Alternative (TI's own way): . /opt/ti-sdk/linux-devkit/environment-setup && cmake -S . -B build
set(CMAKE_SYSTEM_NAME Linux)
set(CMAKE_SYSTEM_PROCESSOR aarch64)

set(TI_SDK "/opt/ti-sdk" CACHE PATH "TI Processor SDK install dir")
set(TI_DEVKIT "${TI_SDK}/linux-devkit/sysroots")
set(CMAKE_SYSROOT "${TI_DEVKIT}/aarch64-oe-linux")

set(_tc "${TI_DEVKIT}/x86_64-arago-linux/usr/bin/aarch64-oe-linux/aarch64-oe-linux-")
set(CMAKE_C_COMPILER   "${_tc}gcc")
set(CMAKE_CXX_COMPILER "${_tc}g++")
set(CMAKE_AR           "${_tc}ar" CACHE FILEPATH "")
set(CMAKE_STRIP        "${_tc}strip" CACHE FILEPATH "")

# Cortex-A72 cores on TDA4VM
set(CMAKE_C_FLAGS_INIT   "-mcpu=cortex-a72")
set(CMAKE_CXX_FLAGS_INIT "-mcpu=cortex-a72")

set(CMAKE_FIND_ROOT_PATH_MODE_PROGRAM NEVER)
set(CMAKE_FIND_ROOT_PATH_MODE_LIBRARY ONLY)
set(CMAKE_FIND_ROOT_PATH_MODE_INCLUDE ONLY)
set(CMAKE_FIND_ROOT_PATH_MODE_PACKAGE ONLY)

set(ENV{PKG_CONFIG_SYSROOT_DIR} "${CMAKE_SYSROOT}")
set(ENV{PKG_CONFIG_LIBDIR} "${CMAKE_SYSROOT}/usr/lib/pkgconfig:${CMAKE_SYSROOT}/usr/share/pkgconfig")
set(ENV{PKG_CONFIG_PATH} "")

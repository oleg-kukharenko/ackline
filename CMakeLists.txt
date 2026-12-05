# SPDX-License-Identifier: Apache-2.0
cmake_minimum_required(VERSION 3.16)
project(ackline_ble LANGUAGES C CXX)

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE RelWithDebInfo)
endif()

add_compile_options(-Wall -Wextra)

find_package(PkgConfig REQUIRED)
pkg_check_modules(SYSTEMD REQUIRED IMPORTED_TARGET libsystemd>=245)

# Shared wire/on-disk format: record, CRC, Control commands, Status.
add_library(journal_proto STATIC proto/journal_proto.cpp)
target_include_directories(journal_proto PUBLIC proto)

# Header-only sd-bus / logging helpers shared by both programs.
add_library(jp_common INTERFACE)
target_include_directories(jp_common INTERFACE common)
target_link_libraries(jp_common INTERFACE PkgConfig::SYSTEMD)

# Journal storage (peripheral side only).
add_library(journal_store STATIC
  src/peripheral/journal.cpp
  src/peripheral/ack_store.cpp
  src/peripheral/lost_records.cpp)
target_include_directories(journal_store PUBLIC src/peripheral)
target_link_libraries(journal_store PUBLIC journal_proto)

add_executable(ackline-peripheral
  src/peripheral/main.cpp
  src/peripheral/gatt_objects.cpp)
target_link_libraries(ackline-peripheral PRIVATE journal_store jp_common)

add_library(ackline_receiver STATIC src/client/receiver.cpp src/client/heartbeat.cpp)
target_include_directories(ackline_receiver PUBLIC src/client)
target_link_libraries(ackline_receiver PUBLIC journal_proto)

add_executable(ackline-client src/client/main.cpp)
target_link_libraries(ackline-client PRIVATE ackline_receiver journal_store jp_common)

enable_testing()
add_executable(test_receiver tests/test_receiver.cpp)
target_link_libraries(test_receiver PRIVATE ackline_receiver)
add_test(NAME receiver COMMAND test_receiver)

add_executable(test_proto tests/test_proto.cpp)
target_link_libraries(test_proto PRIVATE journal_proto)
add_test(NAME journal_proto COMMAND test_proto)

add_executable(test_journal tests/test_journal.cpp)
target_link_libraries(test_journal PRIVATE journal_store)
add_test(NAME journal_store COMMAND test_journal)

add_executable(test_heartbeat tests/test_heartbeat.cpp)
target_link_libraries(test_heartbeat PRIVATE ackline_receiver)
add_test(NAME heartbeat COMMAND test_heartbeat)

# J1939 request logic (docs/test-bench.md): portable C11, libc only.
add_library(j1939req STATIC src/j1939req/j1939req.c)
target_include_directories(j1939req PUBLIC src/j1939req)

add_executable(j1939-req src/j1939req/j1939_req_main.c)
target_link_libraries(j1939-req PRIVATE j1939req)

add_executable(test_j1939req tests/test_j1939req.c)
target_link_libraries(test_j1939req PRIVATE j1939req)
add_test(NAME j1939req COMMAND test_j1939req)

# Bus-reading core (docs/test-bench.md): portable C11, libc only, includes
# libj1939req's source unchanged. Shared, so that its dependencies can be
# checked with readelf (test B8).
add_library(cancore SHARED src/cancore/cancore.c src/j1939req/j1939req.c)
target_include_directories(cancore PUBLIC src/cancore src/j1939req)
set_target_properties(cancore PROPERTIES C_VISIBILITY_PRESET default)

add_executable(test_cancore tests/test_cancore.c)
target_link_libraries(test_cancore PRIVATE cancore)
add_test(NAME cancore COMMAND test_cancore)

# can-host (docs/test-bench.md): needs libsocketcan, which is in the TI SDK
# sysroot; skipped where it is missing (the laptop build).
find_path(SOCKETCAN_INCLUDE libsocketcan.h)
find_library(SOCKETCAN_LIB socketcan)
if(SOCKETCAN_INCLUDE AND SOCKETCAN_LIB)
  add_executable(can-host src/canhost/can_host.c)
  target_include_directories(can-host PRIVATE ${SOCKETCAN_INCLUDE})
  target_link_libraries(can-host PRIVATE cancore ${SOCKETCAN_LIB})
  set_target_properties(can-host PROPERTIES INSTALL_RPATH /opt/ackline/lib BUILD_WITH_INSTALL_RPATH ON)
else()
  message(STATUS "libsocketcan not found: can-host is not built")
endif()

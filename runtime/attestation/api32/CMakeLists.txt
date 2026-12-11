# SPDX-License-Identifier: GPL-3.0-only
# Pocket API 32 attestation identity library.
#
# Built as a plain Android NDK shared library and shipped in the API 32 image as
# system/lib64/libpocket_teesim_api32.so. The Manager adds it to the
# pocket-keymaster service's LD_PRELOAD only when the owner selects the
# "teesimulator" backend and an owner-only pocket-teesim.json exists
# (see AttestationPreload32.java).
#
# The key-blob upgrader uses the pinned guest Keymaster and C++ libraries.
cmake_minimum_required(VERSION 3.22)
project(pocket_teesim_api32 LANGUAGES CXX)
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

if(NOT ANDROID OR NOT ANDROID_PLATFORM STREQUAL "android-32")
  message(FATAL_ERROR "This adapter targets the Android 12L guest (android-32)")
endif()
if(NOT ANDROID_STL STREQUAL "none")
  message(FATAL_ERROR "Use ANDROID_STL=none; this adapter links the pinned guest C++ library")
endif()

if(NOT API32_SOURCE OR NOT GUEST_LIBS)
  message(FATAL_ERROR "Set API32_SOURCE to the pinned sources and GUEST_LIBS to API32 system/lib64")
endif()
add_library(pocket_teesim_api32 SHARED boot_context.cpp key_blob_upgrade.cpp)
target_include_directories(pocket_teesim_api32 SYSTEM PRIVATE
  ${API32_SOURCE}/system-keymaster/include ${API32_SOURCE}/libhardware/include
  ${CMAKE_SYSROOT}/usr/include/c++/v1)
target_compile_options(pocket_teesim_api32 PRIVATE -nostdlib++)
target_link_options(pocket_teesim_api32 PRIVATE -nostdlib++ -Wl,--no-undefined)
target_link_libraries(pocket_teesim_api32 PRIVATE
  ${GUEST_LIBS}/libkeymaster_portable.so ${GUEST_LIBS}/libc++.so dl)
target_compile_options(pocket_teesim_api32 PRIVATE -fno-rtti -fno-exceptions -Wall -Wextra -Werror)
target_link_options(pocket_teesim_api32 PRIVATE
  # 16 KiB pages: the guest runtime is built for the host kernel's page size.
  -Wl,-z,max-page-size=16384
  # Keep the interposed names visible and nothing else.
  -Wl,--exclude-libs,ALL)
set_target_properties(pocket_teesim_api32 PROPERTIES
  OUTPUT_NAME pocket_teesim_api32
  LIBRARY_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR})

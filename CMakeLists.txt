cmake_minimum_required(VERSION 3.16)

# Client half of the out-of-process image plugin host.
#
# One library, no executables:
#   imageplugin_runtime  static lib   imageplugin/host.h implementation (spawns
#                                     the sandbox, speaks the framed protocol)
#                                     plus the high-level ImagePluginClient
#
# The sandbox executable (`ivplugin-host`) and the transfer benchmark live in
# the separate ivplugin-host repository; this library only needs the protocol
# headers from image-plugin-sdk.
#
# Standalone build:
#   git submodule update --init --recursive
#   cmake -S . -B build -G "Visual Studio 17 2022" -A x64
#   cmake --build build --config Release

project(ivplugin-client VERSION 1.1.0 LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

if(MSVC)
    # Static CRT matches the consumers that ship a self-contained binary; the
    # value is only a default, a consumer may override it.
    set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
    add_compile_options(/utf-8)
    add_compile_definitions(NOMINMAX WIN32_LEAN_AND_MEAN _CRT_SECURE_NO_WARNINGS
        _CRT_NONSTDC_NO_WARNINGS)
endif()

# Only a standalone build gets the test: a consumer that adds this repository
# with add_subdirectory must not see a test it never builds show up as "Not Run"
# in its own ctest output. Guarding the whole block (instead of defaulting the
# option) also survives a stale ON value left in the consumer's cache.
set(IVPLUGIN_TOP_LEVEL FALSE)
if(CMAKE_SOURCE_DIR STREQUAL CMAKE_CURRENT_SOURCE_DIR)
    set(IVPLUGIN_TOP_LEVEL TRUE)
endif()
option(IVPLUGIN_BUILD_TESTS "Build the client link/smoke test" ${IVPLUGIN_TOP_LEVEL})

# Consumers (ImageViewer, ivplugin-host) set this in their own scope so one SDK
# checkout is shared instead of cloned twice.
if(NOT DEFINED IVPLUGIN_SDK_DIR)
    set(IVPLUGIN_SDK_DIR ${CMAKE_CURRENT_SOURCE_DIR}/image-plugin-sdk)
endif()

if(NOT EXISTS "${IVPLUGIN_SDK_DIR}/CMakeLists.txt")
    message(FATAL_ERROR
        "image-plugin-sdk not found at ${IVPLUGIN_SDK_DIR}. Run "
        "'git submodule update --init --recursive' or pass "
        "-DIVPLUGIN_SDK_DIR=<path-to-image-plugin-sdk>.")
endif()
if(NOT TARGET ImagePluginSdk)
    add_subdirectory(${IVPLUGIN_SDK_DIR}
        ${CMAKE_CURRENT_BINARY_DIR}/image-plugin-sdk EXCLUDE_FROM_ALL)
endif()

# ---- Runtime library -------------------------------------------------------
# imageplugin_host.cpp owns the sandbox process and the pipe plumbing (host.h),
# imageplugin_client.cpp is the high-level API on top of it. Logging goes
# through ivplugin_log.h: LOGI/LOGE resolve to the consumer's log.h when
# IVPLUGIN_USE_EXTERNAL_LOG is defined, otherwise to stderr.
add_library(imageplugin_runtime STATIC
    src/imageplugin_client.cpp
    src/imageplugin_host.cpp
    src/plugin_manifest.cpp)
add_library(ivplugin::client ALIAS imageplugin_runtime)
target_link_libraries(imageplugin_runtime PUBLIC ImagePluginSdk)
# BUILD_INTERFACE keeps the path out of any future install(EXPORT).
target_include_directories(imageplugin_runtime PUBLIC
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>)

# ---- Smoke test ------------------------------------------------------------
# Links the library and initialises the client without a sandbox on disk: proves
# the library has no leftover application dependency and that the stderr log
# shim links on its own.
if(IVPLUGIN_TOP_LEVEL AND IVPLUGIN_BUILD_TESTS)
    enable_testing()
    add_executable(ivplugin-client-smoke tests/client_smoke.cpp)
    target_link_libraries(ivplugin-client-smoke PRIVATE imageplugin_runtime)
    add_test(NAME ivplugin-client-smoke COMMAND ivplugin-client-smoke)

    add_executable(ivplugin-client-manifest-test tests/plugin_manifest_test.cpp)
    target_link_libraries(ivplugin-client-manifest-test
        PRIVATE imageplugin_runtime)
    add_test(NAME ivplugin-client-manifest-test
        COMMAND ivplugin-client-manifest-test)

    # Defensive parser for the IVP_OP_QUERY_PERF blob. Header-only, so it needs
    # no sandbox and no plugin on disk.
    add_executable(ivplugin-client-perf-test tests/perf_snapshot_test.cpp)
    target_link_libraries(ivplugin-client-perf-test PRIVATE imageplugin_runtime)
    add_test(NAME ivplugin-client-perf-test COMMAND ivplugin-client-perf-test)
endif()

cmake_minimum_required(VERSION 3.29)
# The oldest macOS ssg runs on. scripts/release.sh reads it, and the version
# below, from here.
set(CMAKE_OSX_DEPLOYMENT_TARGET "14.0" CACHE STRING "The oldest macOS to run on")
project(ssg VERSION 0.2.2 LANGUAGES CXX)
# Lua's sources are .c files compiled as C++; CMake still wants C enabled to
# know them.
enable_language(C)
if(APPLE)
  # Objective-C++ for the platform module, enabled here because the binary at
  # the top links it.
  enable_language(OBJCXX)
  set(CMAKE_OBJCXX_STANDARD 23)
endif()

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
# ssg uses no C++ modules. Scanning for them runs clang-scan-deps, which
# cannot find the standard library headers under the Nix Linux wrapper.
set(CMAKE_CXX_SCAN_FOR_MODULES OFF)

option(SSG_WERROR "Treat warnings as errors" ON)
option(SSG_SANITIZE "Build with AddressSanitizer and UndefinedBehaviorSanitizer" OFF)
option(SSG_TSAN "Build with ThreadSanitizer" OFF)
option(SSG_TESTS "Build the tests" ON)

# Link-time optimization for release builds, where the toolchain has it (the
# Linux shell lacks LLVM's archiver, and only the macOS daemon needs speed).
if(CMAKE_BUILD_TYPE STREQUAL "Release")
  include(CheckIPOSupported)
  check_ipo_supported(RESULT ipo_supported OUTPUT ipo_output LANGUAGES CXX)
  if(ipo_supported)
    set(CMAKE_INTERPROCEDURAL_OPTIMIZATION ON)
  else()
    message(STATUS "Link-time optimization unavailable; building without it")
  endif()
endif()

# libFuzzer targets for the protocol and the reducer (needs LLVM clang with
# libFuzzer, as in the Linux dev shell): cmake -B build/fuzz -DSSG_FUZZ=ON.
# Every library is built with coverage and sanitizers, so the fuzzer sees the
# branches of the code it drives, not only of its own entry point; the fuzz
# targets alone link libFuzzer's main.
option(SSG_FUZZ "Build the fuzz targets" OFF)
if(SSG_FUZZ)
  add_compile_options(-fsanitize=fuzzer-no-link,address,undefined)
  add_link_options(-fsanitize=address,undefined)
endif()

add_library(ssg_options INTERFACE)
target_compile_options(ssg_options INTERFACE -Wall -Wextra -Wpedantic -Wshadow -Wconversion
                                             -Wno-sign-conversion $<$<BOOL:${SSG_WERROR}>:-Werror>)
if(SSG_SANITIZE)
  target_compile_options(ssg_options INTERFACE -fsanitize=address,undefined -fno-omit-frame-pointer
                                               -fno-sanitize-recover=all)
  target_link_options(ssg_options INTERFACE -fsanitize=address,undefined)
endif()
if(SSG_TSAN)
  target_compile_options(ssg_options INTERFACE -fsanitize=thread -fno-omit-frame-pointer)
  target_link_options(ssg_options INTERFACE -fsanitize=thread)
endif()

# glaze is header-only. Its CMake package requires OpenSSL for glaze's
# networking, which ssg does not use, so find the headers alone.
find_path(glaze_include glaze/glaze.hpp REQUIRED)
add_library(ssg_glaze INTERFACE)
target_include_directories(ssg_glaze SYSTEM INTERFACE ${glaze_include})

# Modules share one suite. The macOS daemon also has a separate executable
# so it can run against a simulated platform without linking native actions.
if(SSG_TESTS)
  find_package(doctest REQUIRED)
  enable_testing()
  add_executable(ssg_tests src/test_main.cpp)
  target_link_libraries(ssg_tests PRIVATE ssg_options doctest::doctest)
  add_test(NAME ssg COMMAND ssg_tests)
endif()

add_subdirectory(third_party)
add_subdirectory(src)

# A developer benchmark, separate from ssg bench (which switches real apps).
if(SSG_TESTS)
  add_executable(ssg_benchmark EXCLUDE_FROM_ALL bench/benchmark.cpp)
  target_link_libraries(ssg_benchmark PRIVATE ssg_config ssg_proto ssg_record ssg_options)
  target_compile_definitions(ssg_benchmark PRIVATE SSG_EXAMPLE_CONFIG="${PROJECT_SOURCE_DIR}/examples/init.lua")
endif()

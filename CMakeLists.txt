# Copyright (c) 2018-2026 Giuseppe Marino
# SPDX-License-Identifier: BSD-3-Clause

cmake_minimum_required(VERSION 3.20)

file(STRINGS "${CMAKE_CURRENT_SOURCE_DIR}/dist.info" _tdlua_dist_version_line
     REGEX "^version[ \t]*=")
string(REGEX MATCH "\"([0-9]+\\.[0-9]+(\\.[0-9]+)?)\""
       _tdlua_dist_version_match "${_tdlua_dist_version_line}")
if(NOT _tdlua_dist_version_match)
  message(FATAL_ERROR "Unable to read TDLua version from dist.info")
endif()
set(_tdlua_base_version "${CMAKE_MATCH_1}")
project(tdlua VERSION "${_tdlua_base_version}" LANGUAGES C CXX)

# MSVC otherwise defaults to synchronous exception handling, which disables
# the C++ unwinding required by TDLua's exception-safe cleanup paths.
if(MSVC)
  add_compile_options($<$<COMPILE_LANGUAGE:CXX>:/EHsc>)
endif()

set(CMAKE_POSITION_INDEPENDENT_CODE ON)
# Keep the compilation database enabled for clangd and static analysis. This
# is a project setting rather than a user-selectable backend option.
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)
set(TDLUA_BASE_VERSION "${PROJECT_VERSION}")
option(TDLUA_BUILD_TESTS "Build TDLua regression tests" ON)
option(TDLUA_BUILD_LIBUV_POC "Build the E1.4A libuv readiness proof of concept" OFF)
option(TDLUA_BUILD_CQUEUES_TEST "Build the opt-in cqueues readiness adapter test" OFF)
option(TDLUA_BUILD_BENCHMARK "Build the opt-in real-TDLib readiness benchmark" OFF)
option(TDLUA_BUILD_CABI_REAL_HOST "Build the opt-in real-TDLib C ABI host test" OFF)
set(TDLUA_CQUEUES_PREFIX "" CACHE STRING
    "Install prefix containing cqueues for the cqueues readiness test")
option(TDLUA_MEDIA "Build the optional local media runtime and pinned native adapters" OFF)
option(TDLUA_LINUX_RELEASE "Build a Linux ELF release artifact without external TDLib or libav DSOs" OFF)
if(TDLUA_LINUX_RELEASE)
  if(NOT CMAKE_SYSTEM_NAME STREQUAL "Linux")
    message(FATAL_ERROR "TDLUA_LINUX_RELEASE is an ELF build profile")
  endif()
  set(CMAKE_SKIP_INSTALL_RPATH TRUE)
endif()
option(TDLUA_BUNDLED_TDLIB "Build the TDLib copy in the td subdirectory" ON)
set(TDLUA_TDLIB_CODEGEN_BUILD_DIR "" CACHE PATH
    "Existing bundled TDLua build containing TDLib native codec tools (required for native builds with TDLUA_BUNDLED_TDLIB=OFF)")
option(TDLUA_NATIVE_BACKEND "Build TDLua against TDLib's native C++ interface" OFF)
option(TDLUA_DISABLE_SYNC_FAST_PATH
       "Never execute a managed request synchronously" OFF)
# Set below when the classifier cannot be trusted for the linked TDLib.
set(TDLUA_FAST_PATH_DISABLED OFF)
option(TDLUA_ENABLE_SANITIZERS
       "Enable AddressSanitizer and UndefinedBehaviorSanitizer for TDLua targets"
       OFF)

function(tdlua_enable_sanitizers target)
  if(TDLUA_ENABLE_SANITIZERS)
    if(NOT CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
      message(FATAL_ERROR
              "TDLUA_ENABLE_SANITIZERS requires a GCC- or Clang-compatible compiler")
    endif()
    target_compile_options(${target} PRIVATE
        -fsanitize=address,undefined
        -fno-omit-frame-pointer
        -fno-sanitize=vptr)
    target_link_options(${target} PRIVATE -fsanitize=address,undefined)
  endif()
endfunction()

# A PE/COFF DLL exposes only the names listed in its module definition file, so
# it does not re-export the symbols of the static libraries it was linked
# against. Native-backend tests that build td_api values themselves therefore
# link the same static TDLib as the module. On ELF and Mach-O the module's own
# symbols remain visible to the tests and the link set is unchanged.
function(tdlua_link_native_test_tdlib target)
  if(_tdlua_backend STREQUAL "native" AND WIN32)
    target_link_libraries(${target} PRIVATE Td::TdStatic)
  endif()
endfunction()

if(TDLUA_ENABLE_SANITIZERS AND CMAKE_SYSTEM_NAME STREQUAL "Linux")
  execute_process(
      COMMAND "${CMAKE_CXX_COMPILER}" -print-file-name=libasan.so
      OUTPUT_VARIABLE _tdlua_asan_runtime
      OUTPUT_STRIP_TRAILING_WHITESPACE
      RESULT_VARIABLE _tdlua_asan_result)
  execute_process(
      COMMAND "${CMAKE_CXX_COMPILER}" -print-file-name=libubsan.so
      OUTPUT_VARIABLE _tdlua_ubsan_runtime
      OUTPUT_STRIP_TRAILING_WHITESPACE
      RESULT_VARIABLE _tdlua_ubsan_result)
  if(NOT _tdlua_asan_result EQUAL 0
     OR NOT _tdlua_ubsan_result EQUAL 0
     OR NOT IS_ABSOLUTE "${_tdlua_asan_runtime}"
     OR NOT IS_ABSOLUTE "${_tdlua_ubsan_runtime}")
    message(FATAL_ERROR
            "Unable to locate ASan/UBSan runtimes for sanitized Lua tests")
  endif()
  set(_tdlua_sanitizer_test_environment
      "LD_PRELOAD=${_tdlua_asan_runtime}:${_tdlua_ubsan_runtime}")
endif()

function(tdlua_enable_sanitizer_test_runtime)
  if(_tdlua_sanitizer_test_environment)
    set_tests_properties(${ARGV}
        PROPERTIES ENVIRONMENT "${_tdlua_sanitizer_test_environment}")
  endif()
endfunction()

set(_tdlua_backend_was_defined FALSE)
if(DEFINED TDLUA_BACKEND)
  set(_tdlua_backend_was_defined TRUE)
endif()
set(TDLUA_BACKEND "json" CACHE STRING
    "TDLua backend to build (json or native)")
set_property(CACHE TDLUA_BACKEND PROPERTY STRINGS json native)
set(TDLUA_NATIVE_SHARDS "16" CACHE STRING
    "Number of generated native codec translation units")
option(TDLUA_JSON_STATIC
       "Link the JSON backend against the static TDLib JSON library" OFF)
option(TDLUA_TD_STATIC "Legacy alias for TDLUA_JSON_STATIC" OFF)

# TDLUA_NATIVE_BACKEND is retained for existing build scripts. The explicit
# backend option is the canonical interface for new builds.
if(TDLUA_NATIVE_BACKEND)
  message(DEPRECATION
          "TDLUA_NATIVE_BACKEND is deprecated; use -DTDLUA_BACKEND=native")
  if(_tdlua_backend_was_defined AND NOT TDLUA_BACKEND STREQUAL "native")
    message(WARNING
            "TDLUA_NATIVE_BACKEND=ON overrides TDLUA_BACKEND=${TDLUA_BACKEND}; "
            "use TDLUA_BACKEND=native explicitly")
  endif()
  set(_tdlua_backend "native")
else()
  set(_tdlua_backend "${TDLUA_BACKEND}")
endif()
# Keep the cache and generated package metadata aligned with the effective
# backend, including when the deprecated native alias selected it.
set(TDLUA_BACKEND "${_tdlua_backend}" CACHE STRING
    "TDLua backend to build (json or native)" FORCE)
if(_tdlua_backend STREQUAL "native")
  set(_tdlua_native_backend ON)
elseif(_tdlua_backend STREQUAL "json")
  set(_tdlua_native_backend OFF)
else()
  message(FATAL_ERROR
          "TDLUA_BACKEND must be either 'json' or 'native'")
endif()

if(NOT TDLUA_NATIVE_SHARDS MATCHES "^[1-9][0-9]*$")
  message(FATAL_ERROR "TDLUA_NATIVE_SHARDS must be a positive integer")
endif()

if(TDLUA_TD_STATIC)
  if(NOT TDLUA_JSON_STATIC)
    message(STATUS
            "TDLUA_TD_STATIC is deprecated; enabling TDLUA_JSON_STATIC")
  endif()
  set(_tdlua_legacy_json_static ON)
endif()

set(_tdlua_json_static "${TDLUA_JSON_STATIC}")
if(TDLUA_LINUX_RELEASE AND _tdlua_backend STREQUAL "json")
  set(_tdlua_json_static ON)
endif()
if(DEFINED _tdlua_legacy_json_static)
  set(_tdlua_json_static ON)
endif()
if(_tdlua_backend STREQUAL "native" AND TDLUA_JSON_STATIC)
  message(WARNING
          "TDLUA_JSON_STATIC is ignored for the native backend; native is always static")
  set(_tdlua_json_static OFF)
endif()
set(TDLUA_JSON_STATIC "${_tdlua_json_static}")

set(TDLUA_TDLIB_VERSION "")
set(TDLUA_LUA_VERSION "" CACHE STRING "Lua version used for the module installation path")
set(TDLUA_LUA_MODULE_DIR "" CACHE STRING "Installation directory for the tdlua Lua module")
include(GNUInstallDirs)

# TDLib has its own CTest and benchmark targets. TDLua controls its tests
# below, so keep the vendored dependency from adding its full test tree.
set(BUILD_TESTING OFF CACHE BOOL "Disable TDLib tests when building TDLua" FORCE)

# Test builds expose diagnostic-only Lua methods from the module. Refuse to
# install that module so a default test build cannot become a release package.
if(TDLUA_BUILD_TESTS)
  install(CODE [[
    message(FATAL_ERROR
      "This TDLua build includes test instrumentation and cannot be installed. Reconfigure with -DTDLUA_BUILD_TESTS=OFF.")
  ]])
endif()

set(TDLUA_LUA_IMPLEMENTATION "auto" CACHE STRING "Lua implementation: auto, lua or luajit")
set_property(CACHE TDLUA_LUA_IMPLEMENTATION PROPERTY STRINGS auto lua luajit)
if(NOT TDLUA_LUA_IMPLEMENTATION MATCHES "^(auto|lua|luajit)$")
    message(FATAL_ERROR "TDLUA_LUA_IMPLEMENTATION must be auto, lua or luajit")
endif()
if(TDLUA_LUA_IMPLEMENTATION STREQUAL "luajit")
    find_package(PkgConfig QUIET)
    if(PkgConfig_FOUND)
        pkg_check_modules(LUAJIT QUIET luajit)
    endif()
    find_path(LUA_INCLUDE_DIR NAMES luajit.h HINTS ${LUAJIT_INCLUDE_DIRS}
        PATH_SUFFIXES luajit-2.1)
    find_library(LUA_LIBRARY NAMES luajit-5.1 luajit HINTS ${LUAJIT_LIBRARY_DIRS})
    if(NOT LUA_INCLUDE_DIR OR NOT LUA_LIBRARY)
        message(FATAL_ERROR "LuaJIT 2.1 development headers and library were not found")
    endif()
    set(TDLUA_LUA_VERSION "5.1" CACHE STRING "LuaJIT installation ABI" FORCE)
    if(NOT LUA_EXECUTABLE)
        find_program(LUA_EXECUTABLE NAMES luajit)
    endif()
endif()

if(TDLUA_LUA_VERSION AND LUA_INCLUDE_DIR AND LUA_LIBRARY)
  # Older CMake FindLua modules do not recognize Lua 5.5 headers. When the
  # caller supplies an explicit Lua version and paths, use those paths
  # directly and add the libraries needed by a static Lua build.
  set(LUA_VERSION_STRING "${TDLUA_LUA_VERSION}")
  set(LUA_INCLUDE_DIRS "${LUA_INCLUDE_DIR}")
  set(LUA_LIBRARIES "${LUA_LIBRARY}")
  if(UNIX AND NOT APPLE AND NOT BEOS)
    find_library(LUA_MATH_LIBRARY m)
    if(LUA_MATH_LIBRARY)
      list(APPEND LUA_LIBRARIES "${LUA_MATH_LIBRARY}")
    endif()
    if(LUA_LIBRARY MATCHES "\\.a$" AND CMAKE_DL_LIBS)
      list(APPEND LUA_LIBRARIES "${CMAKE_DL_LIBS}")
    endif()
  endif()
elseif(TDLUA_LUA_VERSION)
  find_package(Lua ${TDLUA_LUA_VERSION} EXACT REQUIRED)
else()
  find_package(Lua REQUIRED)
endif()
if(NOT LUA_INCLUDE_DIRS)
  set(LUA_INCLUDE_DIRS "${LUA_INCLUDE_DIR}")
endif()

include("${CMAKE_CURRENT_SOURCE_DIR}/cmake/LuaRuntime.cmake")

if(TDLUA_BUNDLED_TDLIB)
  # TDLib defines both targets internally, but install only the library form
  # needed by the selected backend.
  if(_tdlua_backend STREQUAL "json" AND NOT _tdlua_json_static)
    set(TD_INSTALL_SHARED_LIBRARIES ON CACHE BOOL "" FORCE)
    set(TD_INSTALL_STATIC_LIBRARIES OFF CACHE BOOL "" FORCE)
  else()
    set(TD_INSTALL_SHARED_LIBRARIES OFF CACHE BOOL "" FORCE)
    set(TD_INSTALL_STATIC_LIBRARIES ON CACHE BOOL "" FORCE)
  endif()
  add_subdirectory(td)
  if(_tdlua_native_backend)
    set(_tdlua_tdjson_private_target tdjson_private)
  endif()
else()
  if(_tdlua_native_backend)
    file(STRINGS "${CMAKE_CURRENT_SOURCE_DIR}/td/CMakeLists.txt"
         _tdlua_tdlib_project_line REGEX "^project\\(TDLib VERSION ")
    string(REGEX MATCH "VERSION ([0-9]+\\.[0-9]+\\.[0-9]+)"
           _tdlua_tdlib_project_match "${_tdlua_tdlib_project_line}")
    if(NOT _tdlua_tdlib_project_match)
      message(FATAL_ERROR
              "Native external TDLib requires the pinned td submodule source to validate the codec schema version")
    endif()
    set(_tdlua_tdlib_source_version "${CMAKE_MATCH_1}")
    find_package(Td "${_tdlua_tdlib_source_version}" EXACT CONFIG REQUIRED)
    if(NOT TARGET Td::TdStatic)
      message(FATAL_ERROR
              "The selected TDLib package does not export the required Td::TdStatic target")
    endif()

    find_program(_tdlua_git_executable git)
    if(NOT _tdlua_git_executable)
      message(FATAL_ERROR
              "Native external TDLib needs git to verify the td submodule matches this checkout's pinned schema source")
    endif()
    execute_process(
        COMMAND "${_tdlua_git_executable}" -C "${CMAKE_CURRENT_SOURCE_DIR}" ls-tree HEAD td
        OUTPUT_VARIABLE _tdlua_pinned_td_entry
        OUTPUT_STRIP_TRAILING_WHITESPACE
        RESULT_VARIABLE _tdlua_gitlink_result)
    execute_process(
        COMMAND "${_tdlua_git_executable}" -C "${CMAKE_CURRENT_SOURCE_DIR}/td" rev-parse HEAD
        OUTPUT_VARIABLE _tdlua_td_source_commit
        OUTPUT_STRIP_TRAILING_WHITESPACE
        RESULT_VARIABLE _tdlua_td_commit_result)
    string(REGEX MATCH "160000 commit ([0-9a-f]+)[ \t]+td$"
           _tdlua_gitlink_match "${_tdlua_pinned_td_entry}")
    set(_tdlua_pinned_td_commit "${CMAKE_MATCH_1}")
    if(NOT _tdlua_gitlink_result EQUAL 0 OR NOT _tdlua_td_commit_result EQUAL 0
       OR NOT _tdlua_pinned_td_commit
       OR NOT _tdlua_td_source_commit STREQUAL _tdlua_pinned_td_commit)
      message(FATAL_ERROR
              "The td submodule checkout does not match the commit pinned by this TDLua revision; refusing to generate a native codec from an unverified schema")
    endif()
    execute_process(
        COMMAND "${_tdlua_git_executable}" -C "${CMAKE_CURRENT_SOURCE_DIR}/td" status --porcelain
        OUTPUT_VARIABLE _tdlua_td_source_changes
        OUTPUT_STRIP_TRAILING_WHITESPACE
        RESULT_VARIABLE _tdlua_td_status_result)
    if(NOT _tdlua_td_status_result EQUAL 0 OR _tdlua_td_source_changes)
      message(FATAL_ERROR
              "The td submodule has local changes; external native codec generation requires the clean pinned schema source")
    endif()

    if(NOT TDLUA_TDLIB_CODEGEN_BUILD_DIR)
      message(FATAL_ERROR
              "Native external TDLib requires -DTDLUA_TDLIB_CODEGEN_BUILD_DIR=<existing bundled build>; the TDLib install package does not export its native codec generator or schema compiler")
    endif()
    get_filename_component(_tdlua_codegen_build_dir
                           "${TDLUA_TDLIB_CODEGEN_BUILD_DIR}" REALPATH)
    if(NOT EXISTS "${_tdlua_codegen_build_dir}/CMakeCache.txt")
      message(FATAL_ERROR
              "TDLUA_TDLIB_CODEGEN_BUILD_DIR is not a configured TDLua build: ${_tdlua_codegen_build_dir}")
    endif()
    file(STRINGS "${_tdlua_codegen_build_dir}/CMakeCache.txt"
         _tdlua_codegen_home_line REGEX "^CMAKE_HOME_DIRECTORY:INTERNAL=")
    file(STRINGS "${_tdlua_codegen_build_dir}/CMakeCache.txt"
         _tdlua_codegen_backend_line REGEX "^TDLUA_BACKEND:STRING=")
    file(STRINGS "${_tdlua_codegen_build_dir}/CMakeCache.txt"
         _tdlua_codegen_bundled_line REGEX "^TDLUA_BUNDLED_TDLIB:BOOL=")
    file(STRINGS "${_tdlua_codegen_build_dir}/CMakeCache.txt"
         _tdlua_codegen_compiler_line
         REGEX "^CMAKE_CXX_COMPILER:(FILEPATH|STRING)=")
    string(REPLACE "CMAKE_HOME_DIRECTORY:INTERNAL=" ""
           _tdlua_codegen_home "${_tdlua_codegen_home_line}")
    string(REPLACE "TDLUA_BACKEND:STRING=" ""
           _tdlua_codegen_backend "${_tdlua_codegen_backend_line}")
    string(REPLACE "TDLUA_BUNDLED_TDLIB:BOOL=" ""
           _tdlua_codegen_bundled "${_tdlua_codegen_bundled_line}")
    string(REGEX REPLACE "^CMAKE_CXX_COMPILER:(FILEPATH|STRING)=" ""
           _tdlua_codegen_compiler "${_tdlua_codegen_compiler_line}")
    get_filename_component(_tdlua_source_dir_real "${CMAKE_CURRENT_SOURCE_DIR}" REALPATH)
    get_filename_component(_tdlua_codegen_home_real "${_tdlua_codegen_home}" REALPATH)
    get_filename_component(_tdlua_compiler_real "${CMAKE_CXX_COMPILER}" REALPATH)
    get_filename_component(_tdlua_codegen_compiler_real "${_tdlua_codegen_compiler}" REALPATH)
    if(NOT _tdlua_codegen_home_real STREQUAL _tdlua_source_dir_real
       OR NOT _tdlua_codegen_backend STREQUAL "native"
       OR NOT _tdlua_codegen_bundled STREQUAL "ON"
       OR NOT _tdlua_codegen_compiler_real STREQUAL _tdlua_compiler_real)
      message(FATAL_ERROR
              "TDLUA_TDLIB_CODEGEN_BUILD_DIR must be a bundled native build of this source tree using the same C++ compiler")
    endif()
    # The bundled build names the codec library and the schema compiler after
    # the active toolchain: MSVC produces tdtl.lib, the Unix linkers produce
    # libtdtl.a, and a Windows host always appends .exe to the compiler.
    if(MSVC)
      set(_tdlua_codegen_library_name "tdtl.lib")
    else()
      set(_tdlua_codegen_library_name "libtdtl.a")
    endif()
    if(WIN32)
      set(_tdlua_codegen_tl_parser_name "tl-parser.exe")
    else()
      set(_tdlua_codegen_tl_parser_name "tl-parser")
    endif()
    set(_tdlua_codegen_library_relative "td/tdtl/${_tdlua_codegen_library_name}")
    set(_tdlua_codegen_tl_parser_relative
        "td/td/generate/tl-parser/${_tdlua_codegen_tl_parser_name}")
    foreach(_tdlua_codegen_artifact
            "${_tdlua_codegen_library_relative}"
            "${_tdlua_codegen_tl_parser_relative}"
            "td/tdutils/td/utils/config.h")
      if(NOT EXISTS "${_tdlua_codegen_build_dir}/${_tdlua_codegen_artifact}")
        message(FATAL_ERROR
                "Missing TDLib codec tool artifact '${_tdlua_codegen_artifact}' in ${_tdlua_codegen_build_dir}; build the bundled native codec tools once first")
      endif()
    endforeach()
    set(_tdlua_native_codegen_library
        "${_tdlua_codegen_build_dir}/${_tdlua_codegen_library_relative}")
    set(_tdlua_native_tl_parser
        "${_tdlua_codegen_build_dir}/${_tdlua_codegen_tl_parser_relative}")
    get_target_property(_tdlua_native_td_include_dirs
        Td::TdStatic INTERFACE_INCLUDE_DIRECTORIES)
    if(NOT _tdlua_native_td_include_dirs)
      message(FATAL_ERROR
              "The imported Td::TdStatic target does not export its include directory")
    endif()
    if(TDLUA_BUILD_TESTS)
      set(_tdlua_external_td_json_header_found FALSE)
      foreach(_tdlua_td_include_dir IN LISTS _tdlua_native_td_include_dirs)
        if(EXISTS "${_tdlua_td_include_dir}/td/telegram/td_api_json.h")
          set(_tdlua_external_td_json_header_found TRUE)
        endif()
      endforeach()
      if(NOT _tdlua_external_td_json_header_found)
        message(FATAL_ERROR
                "Native tests with external TDLib require td/telegram/td_api_json.h in the imported TDLib include directory")
      endif()
    endif()
    set(_tdlua_tdjson_private_target Td::tdjson_private)
  else()
    find_package(Td CONFIG REQUIRED)
  endif()
endif()

if(TDLUA_CALLS)
  message(FATAL_ERROR "VoIP bindings have been removed; TDLUA_CALLS is no longer supported")
endif()

# The TDLib versions involved in this build, read after
# find_package/add_subdirectory so the package has set Td_DIR.
#
# _tdlua_submodule_tdlib_version: the pinned td/ checkout, when it exists. Its
# sources are what the classifier is generated from.
# _tdlua_package_tdlib_version: the TDLib that find_package selected. With the
# bundled build that is the same checkout; with TDLUA_BUNDLED_TDLIB=OFF it is the
# installed package, which may differ.
set(_tdlua_submodule_tdlib_version "")
if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/td/CMakeLists.txt")
  file(STRINGS "${CMAKE_CURRENT_SOURCE_DIR}/td/CMakeLists.txt" _tdlib_project_line
       REGEX "^project\\(TDLib VERSION ")
  string(REGEX MATCH "VERSION ([0-9]+\\.[0-9]+\\.[0-9]+)"
         _tdlib_project_match "${_tdlib_project_line}")
  if(_tdlib_project_match)
    set(_tdlua_submodule_tdlib_version "${CMAKE_MATCH_1}")
  endif()
endif()

set(_tdlua_package_tdlib_version "")
if(Td_DIR AND EXISTS "${Td_DIR}/TdConfigVersion.cmake")
  file(STRINGS "${Td_DIR}/TdConfigVersion.cmake" _tdlib_version_line
       REGEX "^set\\(PACKAGE_VERSION ")
  string(REGEX MATCH "\"([0-9]+\\.[0-9]+\\.[0-9]+)\""
         _tdlib_version_match "${_tdlib_version_line}")
  if(_tdlib_version_match)
    set(_tdlua_package_tdlib_version "${CMAKE_MATCH_1}")
  endif()
endif()

if(TDLUA_BUNDLED_TDLIB)
  set(_tdlua_linked_tdlib_version "${_tdlua_submodule_tdlib_version}")
elseif(_tdlua_package_tdlib_version STREQUAL "")
  # An external build whose package did not report a version cannot be checked.
  set(_tdlua_linked_tdlib_version "")
else()
  set(_tdlua_linked_tdlib_version "${_tdlua_package_tdlib_version}")
endif()

if(TDLUA_TDLIB_VERSION STREQUAL "")
  if(TDLUA_BUNDLED_TDLIB AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/td/CMakeLists.txt")
    file(STRINGS "${CMAKE_CURRENT_SOURCE_DIR}/td/CMakeLists.txt" _tdlib_project_line
         REGEX "^project\\(TDLib VERSION ")
    string(REGEX MATCH "VERSION ([0-9]+\\.[0-9]+\\.[0-9]+)"
           _tdlib_project_match "${_tdlib_project_line}")
    if(_tdlib_project_match)
      set(TDLUA_TDLIB_VERSION "${CMAKE_MATCH_1}")
    endif()
  elseif(DEFINED TDLib_VERSION)
    set(TDLUA_TDLIB_VERSION "${TDLib_VERSION}")
  elseif(DEFINED Td_VERSION)
    set(TDLUA_TDLIB_VERSION "${Td_VERSION}")
  elseif(DEFINED Td_DIR AND EXISTS "${Td_DIR}/TdConfigVersion.cmake")
    file(STRINGS "${Td_DIR}/TdConfigVersion.cmake" _tdlib_version_line
         REGEX "^set\\(PACKAGE_VERSION ")
    string(REGEX MATCH "\"([0-9]+\\.[0-9]+\\.[0-9]+)\""
           _tdlib_version_match "${_tdlib_version_line}")
    if(_tdlib_version_match)
      set(TDLUA_TDLIB_VERSION "${CMAKE_MATCH_1}")
    endif()
  endif()
endif()
if(TDLUA_TDLIB_VERSION STREQUAL "")
  set(TDLUA_TDLIB_VERSION "unknown")
endif()
set(TDLUA_VERSION_STRING "${TDLUA_BASE_VERSION}-${TDLUA_TDLIB_VERSION}")
message(STATUS "TDLua version: ${TDLUA_VERSION_STRING}")
file(WRITE "${CMAKE_CURRENT_BINARY_DIR}/tdlua-version.txt"
     "${TDLUA_VERSION_STRING}\n")

# The synchronous-request classifier is generated from the pinned TDLib
# sources, but committed, so a JSON build against an installed TDLib does not
# need the td submodule. Whenever the submodule is present the configure step
# regenerates both headers and fails on any difference, which makes a stale
# classifier a build error instead of a silent behaviour change.
set(TDLUA_SYNC_CLASSIFIER_HEADERS
    "sync_classifier_generated.h"
    "sync_classifier_ids_generated.h")
set(_tdlua_sync_classifier_sources
    "${CMAKE_CURRENT_SOURCE_DIR}/td/td/telegram/SynchronousRequests.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/td/td/telegram/SynchronousRequests.h"
    "${CMAKE_CURRENT_SOURCE_DIR}/td/td/telegram/OptionManager.cpp")
set(_tdlua_sync_classifier_sources_present TRUE)
foreach(_source IN LISTS _tdlua_sync_classifier_sources)
  if(NOT EXISTS "${_source}")
    set(_tdlua_sync_classifier_sources_present FALSE)
  endif()
endforeach()
if(_tdlua_sync_classifier_sources_present)
  # The generator describes the sources it reads, so the version in the banner
  # is the submodule's, not the selected package's. A package mismatch is
  # handled below by disabling the fast path, not by failing here.
  if(_tdlua_submodule_tdlib_version STREQUAL "")
    set(_tdlua_sync_classifier_banner_version "${TDLUA_TDLIB_VERSION}")
  else()
    set(_tdlua_sync_classifier_banner_version "${_tdlua_submodule_tdlib_version}")
  endif()
  set(_tdlua_sync_classifier_check_dir
      "${CMAKE_CURRENT_BINARY_DIR}/sync-classifier-check")
  execute_process(
      COMMAND "${CMAKE_COMMAND}"
          "-DTDLIB_SOURCE_DIR=${CMAKE_CURRENT_SOURCE_DIR}/td"
          "-DTDLIB_VERSION=${_tdlua_sync_classifier_banner_version}"
          "-DOUTPUT_DIR=${_tdlua_sync_classifier_check_dir}"
          -P "${CMAKE_CURRENT_SOURCE_DIR}/tools/sync-classifier/generate_sync_classifier.cmake"
      RESULT_VARIABLE _tdlua_sync_classifier_result)
  if(NOT _tdlua_sync_classifier_result EQUAL 0)
    message(FATAL_ERROR
            "Failed to generate the synchronous request classifier from the pinned TDLib sources")
  endif()
  foreach(_header IN LISTS TDLUA_SYNC_CLASSIFIER_HEADERS)
    file(READ "${_tdlua_sync_classifier_check_dir}/${_header}"
         _tdlua_sync_classifier_expected)
    file(READ "${CMAKE_CURRENT_SOURCE_DIR}/include/tdlua/common/${_header}"
         _tdlua_sync_classifier_actual)
    if(NOT _tdlua_sync_classifier_expected STREQUAL
        _tdlua_sync_classifier_actual)
      message(FATAL_ERROR
              "include/tdlua/common/${_header} does not match the pinned TDLib "
              "sources (${_tdlua_sync_classifier_banner_version}). Regenerate it with:\n"
              "  cmake -DTDLIB_SOURCE_DIR=${CMAKE_CURRENT_SOURCE_DIR}/td "
              "-DTDLIB_VERSION=${_tdlua_sync_classifier_banner_version} "
              "-DOUTPUT_DIR=${CMAKE_CURRENT_SOURCE_DIR}/include/tdlua/common "
              "-P ${CMAKE_CURRENT_SOURCE_DIR}/tools/sync-classifier/generate_sync_classifier.cmake")
    endif()
  endforeach()
  set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS
      ${_tdlua_sync_classifier_sources}
      "${CMAKE_CURRENT_SOURCE_DIR}/tools/sync-classifier/generate_sync_classifier.cmake")
else()
  # Without the sources the generator cannot run, so the committed headers are
  # used. They describe TDLib 1.8.71 only.
  set(_tdlua_sync_classifier_source_version "1.8.71")
  if(_tdlua_linked_tdlib_version STREQUAL "${_tdlua_sync_classifier_source_version}")
    message(STATUS
            "TDLib sources not present: using the committed synchronous classifier "
            "generated from TDLib ${_tdlua_sync_classifier_source_version}, which is "
            "the linked TDLib")
  else()
    set(TDLUA_FAST_PATH_DISABLED ON)
    message(WARNING
            "TDLib sources not present and the linked TDLib is "
            "'${_tdlua_linked_tdlib_version}', not the "
            "${_tdlua_sync_classifier_source_version} the committed classifier was "
            "generated from. The managed synchronous fast path is disabled: "
            "execute() always submits. Initialise the td submodule to re-enable it.")
  endif()
endif()

# The sources may also describe a different TDLib than the one selected when the
# build links an installed package. The generated headers would then be
# authoritative for the submodule, not for the library that runs the requests.
if(_tdlua_sync_classifier_sources_present AND
   NOT TDLUA_BUNDLED_TDLIB AND
   NOT _tdlua_package_tdlib_version STREQUAL _tdlua_submodule_tdlib_version)
  set(TDLUA_FAST_PATH_DISABLED ON)
  message(WARNING
          "The pinned td/ sources are TDLib ${_tdlua_submodule_tdlib_version} but "
          "the selected package is ${_tdlua_package_tdlib_version}. The classifier "
          "cannot be generated for the linked TDLib, so the managed synchronous "
          "fast path is disabled: execute() always submits. Point Td_DIR at "
          "${_tdlua_submodule_tdlib_version} or use TDLUA_BUNDLED_TDLIB=ON.")
endif()

if(TDLUA_DISABLE_SYNC_FAST_PATH)
  set(TDLUA_FAST_PATH_DISABLED ON)
  message(STATUS
          "TDLUA_DISABLE_SYNC_FAST_PATH is on: execute() always submits")
endif()

if(_tdlua_backend STREQUAL "native")
  list(APPEND tdlua_srcs
      "src/binding/client.cpp"
      "src/backend/native/runtime.cpp"
      "src/backend/native/client.cpp"
      "src/backend/native/dispatcher.cpp"
      "src/backend/native/binding.cpp"
      "src/common/lua_json.cpp"
  )
else()
  list(APPEND tdlua_srcs
      "src/binding/client.cpp"
      "src/backend/json/client.cpp"
      "src/backend/json/runtime.cpp"
      "src/common/lua_json.cpp"
      "src/backend/json/binding.cpp"
      "src/backend/json/dispatcher.cpp"
  )
endif()
list(APPEND tdlua_srcs "src/common/module_residency.cpp")
# Host C ABI: compiled once per backend, exports opaque readiness handles.
list(APPEND tdlua_srcs "src/host/readiness_c.cpp")

if(_tdlua_backend STREQUAL "native")
  if(NOT _tdlua_native_td_include_dirs)
    set(_tdlua_native_td_include_dirs
        "${CMAKE_CURRENT_SOURCE_DIR}/td/td/generate/auto")
  endif()
  set(TDLUA_NATIVE_GENERATED_DIR "${CMAKE_CURRENT_BINARY_DIR}/generated/tdlua")
  set(TDLUA_NATIVE_GENERATED_HEADER "${TDLUA_NATIVE_GENERATED_DIR}/native_codec_generated.h")
  set(TDLUA_NATIVE_SHARD_COUNT "${TDLUA_NATIVE_SHARDS}")
  set(TDLUA_NATIVE_GENERATED_PARTS)
  math(EXPR _tdlua_last_shard "${TDLUA_NATIVE_SHARDS} - 1")
  foreach(part RANGE 0 ${_tdlua_last_shard})
    list(APPEND TDLUA_NATIVE_GENERATED_PARTS
        "${TDLUA_NATIVE_GENERATED_DIR}/native_codec_${part}.cpp")
  endforeach()
  set(TDLUA_NATIVE_DISPATCH
      "${TDLUA_NATIVE_GENERATED_DIR}/native_codec_dispatch.cpp")
  if(TDLUA_BUNDLED_TDLIB)
    set(TDLUA_TD_API_TLO "${CMAKE_CURRENT_SOURCE_DIR}/td/td/generate/auto/tlo/td_api.tlo")
    set(_tdlua_native_codegen_library_target tdtl)
    if(TARGET tl_generate_tlo)
      set(_tdlua_native_tlo_dependency tl_generate_tlo)
    elseif(EXISTS "${TDLUA_TD_API_TLO}")
      # TDLib omits its executable schema-generation targets while
      # cross-compiling. Reuse the pinned host-generated TLO when available.
      set(_tdlua_native_tlo_dependency)
    else()
      message(FATAL_ERROR
              "Native cross-build requires the pinned TDLib schema file '${TDLUA_TD_API_TLO}'. Generate TDLib sources with a host build first.")
    endif()
  else()
    set(TDLUA_TD_API_TLO "${TDLUA_NATIVE_GENERATED_DIR}/td_api.tlo")
    add_library(tdlua_external_tdtl STATIC IMPORTED GLOBAL)
    set_target_properties(tdlua_external_tdtl PROPERTIES
        IMPORTED_LOCATION "${_tdlua_native_codegen_library}"
        INTERFACE_INCLUDE_DIRECTORIES "${CMAKE_CURRENT_SOURCE_DIR}/td/tdtl")
    add_executable(tdlua_external_tl_parser IMPORTED GLOBAL)
    set_target_properties(tdlua_external_tl_parser PROPERTIES
        IMPORTED_LOCATION "${_tdlua_native_tl_parser}")
    set(_tdlua_native_codegen_library_target tdlua_external_tdtl)
    set(_tdlua_native_tl_schema
        "${CMAKE_CURRENT_SOURCE_DIR}/td/td/generate/scheme/td_api.tl")
    add_custom_command(
        OUTPUT "${TDLUA_TD_API_TLO}"
        COMMAND ${CMAKE_COMMAND} -E make_directory "${TDLUA_NATIVE_GENERATED_DIR}"
        COMMAND $<TARGET_FILE:tdlua_external_tl_parser>
                -e "${TDLUA_TD_API_TLO}" "${_tdlua_native_tl_schema}"
        DEPENDS tdlua_external_tl_parser "${_tdlua_native_tl_schema}"
        COMMENT "Generate TDLib native schema from the pinned td_api.tl"
        VERBATIM)
    add_custom_target(tdlua_native_tlo DEPENDS "${TDLUA_TD_API_TLO}")
    set(_tdlua_native_tlo_dependency tdlua_native_tlo)
  endif()

  add_executable(tdlua_native_generator src/backend/native/generator.cpp)
  target_link_libraries(tdlua_native_generator PRIVATE ${_tdlua_native_codegen_library_target})
  target_compile_features(tdlua_native_generator PRIVATE cxx_std_23)

  add_custom_command(
      OUTPUT "${TDLUA_NATIVE_GENERATED_DIR}/native_codec_generated.stamp"
      BYPRODUCTS "${TDLUA_NATIVE_GENERATED_HEADER}" ${TDLUA_NATIVE_GENERATED_PARTS}
                "${TDLUA_NATIVE_DISPATCH}"
      COMMAND ${CMAKE_COMMAND} -E make_directory "${TDLUA_NATIVE_GENERATED_DIR}"
      COMMAND tdlua_native_generator
              "${TDLUA_TD_API_TLO}"
              "${TDLUA_NATIVE_GENERATED_HEADER}"
              "${TDLUA_NATIVE_GENERATED_DIR}"
              "${TDLUA_NATIVE_SHARD_COUNT}"
      COMMAND ${CMAKE_COMMAND} -E touch "${TDLUA_NATIVE_GENERATED_DIR}/native_codec_generated.stamp"
      DEPENDS tdlua_native_generator ${_tdlua_native_tlo_dependency}
              "${CMAKE_CURRENT_SOURCE_DIR}/td/td/generate/scheme/td_api.tl"
      COMMENT "Generate sharded TDLua native TDLib codec"
      VERBATIM
  )
  add_custom_target(tdlua_native_generated
      DEPENDS "${TDLUA_NATIVE_GENERATED_DIR}/native_codec_generated.stamp")
  if(MSVC)
    # Each generated shard is a large translation unit of TL codec code
    # (~1.2 MB, ~23k lines). TDLib applies /bigobj to its own generated
    # sources for the same reason: the default COFF section limit is too low.
    set_source_files_properties(
        ${TDLUA_NATIVE_GENERATED_PARTS} "${TDLUA_NATIVE_DISPATCH}"
        PROPERTIES COMPILE_OPTIONS "/bigobj")
  endif()
  list(APPEND tdlua_srcs ${TDLUA_NATIVE_GENERATED_PARTS} "${TDLUA_NATIVE_DISPATCH}")
endif()

add_library (tdlua SHARED ${tdlua_srcs})
if(TDLUA_MEDIA)
    include(cmake/Media.cmake)
    tdlua_add_media(tdlua)
endif()


target_include_directories(tdlua PRIVATE
    ${LUA_INCLUDE_DIRS}
    "${CMAKE_CURRENT_SOURCE_DIR}/include"
    "${CMAKE_CURRENT_SOURCE_DIR}/src"
)
if(_tdlua_backend STREQUAL "native")
  target_include_directories(tdlua PRIVATE
      "${TDLUA_NATIVE_GENERATED_DIR}"
      "${_tdlua_native_td_include_dirs}")
  add_dependencies(tdlua tdlua_native_generated)
endif()
target_link_libraries(tdlua PRIVATE ${LUA_LIBRARIES})
if(WIN32)
    # WakeTarget uses Winsock in both test and production builds; keep the
    # coupling outside TDLUA_BUILD_TESTS so the production module links too.
    target_link_libraries(tdlua PRIVATE Ws2_32)
endif()
tdlua_enable_sanitizers(tdlua)
if(_tdlua_backend STREQUAL "native")
  target_compile_features(tdlua PRIVATE cxx_std_23)
  if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(tdlua PRIVATE -fno-sanitize=vptr)
  endif()
else()
  target_compile_features(tdlua PRIVATE cxx_std_11)
endif()
target_compile_definitions(tdlua PRIVATE
    TDLUA_BUILDING_DLL
    "TDLUA_VERSION_STRING=\"${TDLUA_VERSION_STRING}\""
    "TDLUA_BASE_VERSION=\"${TDLUA_BASE_VERSION}\""
    "TDLUA_TDLIB_VERSION=\"${TDLUA_TDLIB_VERSION}\"")
if(TDLUA_FAST_PATH_DISABLED OR TDLUA_DISABLE_SYNC_FAST_PATH)
  target_compile_definitions(tdlua PRIVATE TDLUA_DISABLE_SYNC_FAST_PATH)
endif()
if(_tdlua_backend STREQUAL "json")
  target_compile_definitions(tdlua PRIVATE TDLUA_JSON_BACKEND)
else()
  target_compile_definitions(tdlua PRIVATE TDLUA_NATIVE_BACKEND)
endif()
if(_tdlua_backend STREQUAL "native" AND WIN32)
  # TDLib's Windows headers can pull in Windows.h, whose min/max function-like
  # macros collide with std::min/std::max and numeric_limits::min()/max() used
  # by TDLua's shared headers. NOMINMAX keeps those identifiers macro-free.
  target_compile_definitions(tdlua PRIVATE NOMINMAX)
endif()


set_target_properties(tdlua PROPERTIES PREFIX "")
if(TDLUA_LINUX_RELEASE AND NOT TDLUA_BUILD_TESTS)
  set(_tdlua_exports "${CMAKE_CURRENT_SOURCE_DIR}/cmake/linux-exports.map")
  set_property(TARGET tdlua APPEND PROPERTY LINK_DEPENDS "${_tdlua_exports}")
  target_link_options(tdlua PRIVATE "LINKER:--version-script,${_tdlua_exports}")
endif()
if(_tdlua_backend STREQUAL "native")
  # The native backend is tied to the TDLib C++ ABI and is always static.
  target_link_libraries(tdlua PRIVATE Td::TdStatic)
elseif(_tdlua_json_static)
  target_link_libraries(tdlua PRIVATE Td::TdJsonStatic)
else()
  # The JSON backend uses TDLib's stable C ABI and is replaceable at runtime.
  target_link_libraries(tdlua PRIVATE Td::TdJson)
endif()
if(_tdlua_backend STREQUAL "json" OR _tdlua_backend STREQUAL "native")
  find_package(Threads REQUIRED)
  target_link_libraries(tdlua PRIVATE Threads::Threads)
  if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    # CMAKE_SYSTEM_PROCESSOR describes the target, including cross builds.
    if(NOT CMAKE_SYSTEM_PROCESSOR MATCHES "^(x86_64|amd64|AMD64|aarch64|arm64|ARM64)$")
      message(FATAL_ERROR
              "Threaded TDLua requires Linux glibc x86_64 or aarch64")
    endif()
    include(CheckCSourceCompiles)
    check_c_source_compiles("#include <features.h>\n#ifndef __GLIBC__\n#error glibc required\n#endif\nint main(void) { return 0; }" TDLUA_GLIBC)
    if(NOT TDLUA_GLIBC)
      message(FATAL_ERROR "Threaded TDLua requires a glibc ELF loader with NODELETE")
    endif()
    target_link_options(tdlua PRIVATE -Wl,-z,nodelete)
  elseif(APPLE)
    if(CMAKE_OSX_ARCHITECTURES)
      if(NOT CMAKE_OSX_ARCHITECTURES STREQUAL "arm64")
        message(FATAL_ERROR "macOS TDLua is currently validated only for arm64")
      endif()
    elseif(NOT CMAKE_SYSTEM_PROCESSOR MATCHES "^(arm64|aarch64|ARM64)$")
      message(FATAL_ERROR "macOS TDLua is currently validated only for arm64")
    endif()
    # Lua searches for .so modules on macOS too. Keep the module name expected
    # by require() while CMake emits a Mach-O shared library.
    set_target_properties(tdlua PROPERTIES SUFFIX ".so")
    if(_tdlua_backend STREQUAL "native")
      # Native TDLib links system/Homebrew dylibs such as OpenSSL. Retain their
      # external link directories in the installed module's run path.
      set_property(TARGET tdlua PROPERTY INSTALL_RPATH_USE_LINK_PATH TRUE)
    endif()
  elseif(WIN32)
    if(NOT CMAKE_SIZEOF_VOID_P EQUAL 8
       OR NOT CMAKE_SYSTEM_PROCESSOR MATCHES "^(x86_64|AMD64|amd64|x64|X64)$"
       OR NOT (MINGW OR MSVC))
      message(FATAL_ERROR
              "Windows TDLua requires a 64-bit MinGW or MSVC toolchain")
    endif()
    if(_tdlua_backend STREQUAL "native" AND NOT MSVC)
      # The native backend links TDLib's C++ static libraries, which this
      # project only builds and validates with MSVC on Windows.
      message(FATAL_ERROR
              "The native TDLib backend on Windows requires the MSVC toolchain")
    endif()
    # Lua's Windows loader expects a DLL named after the module. Do not apply
    # ELF or Mach-O loader flags on PE/COFF.
    set_target_properties(tdlua PROPERTIES PREFIX "" SUFFIX ".dll")
  else()
    message(FATAL_ERROR
            "Threaded TDLua currently supports Linux glibc x86_64/aarch64, macOS arm64, and Windows x64 MinGW JSON or MSVC JSON/native")
  endif()
endif()
if(TDLUA_BUNDLED_TDLIB AND UNIX AND _tdlua_backend STREQUAL "json"
   AND NOT _tdlua_json_static)
  if(APPLE)
    set_property(TARGET tdlua APPEND PROPERTY INSTALL_RPATH
        "@loader_path;@loader_path/../..")
  else()
    set_property(TARGET tdlua APPEND PROPERTY INSTALL_RPATH
        "$ORIGIN;$ORIGIN/../..")
  endif()
endif()

if(NOT TDLUA_LUA_VERSION)
  if(LUA_VERSION_STRING)
    string(REGEX MATCH "^[0-9]+\\.[0-9]+" TDLUA_LUA_VERSION_MATCH
           "${LUA_VERSION_STRING}")
    if(TDLUA_LUA_VERSION_MATCH)
      set(TDLUA_LUA_VERSION "${TDLUA_LUA_VERSION_MATCH}")
    else()
      set(TDLUA_LUA_VERSION "${LUA_VERSION_STRING}")
    endif()
  else()
    string(REGEX MATCH "lua([0-9]+\\.[0-9]+)" TDLUA_LUA_VERSION_MATCH
           "${LUA_INCLUDE_DIR}")
    if(CMAKE_MATCH_1)
      set(TDLUA_LUA_VERSION "${CMAKE_MATCH_1}")
    else()
      set(TDLUA_LUA_VERSION "generic")
    endif()
  endif()
endif()
if(TDLUA_LUA_MODULE_DIR STREQUAL "")
    set(TDLUA_LUA_MODULE_DIR
        "${CMAKE_INSTALL_LIBDIR}/lua/${TDLUA_LUA_VERSION}"
        CACHE STRING "Installation directory for the tdlua Lua module" FORCE)
endif()

include(CMakePackageConfigHelpers)
configure_package_config_file(
    "${CMAKE_CURRENT_SOURCE_DIR}/cmake/tdluaConfig.cmake.in"
    "${CMAKE_CURRENT_BINARY_DIR}/tdluaConfig.cmake"
    INSTALL_DESTINATION "${CMAKE_INSTALL_LIBDIR}/cmake/tdlua"
)
write_basic_package_version_file(
    "${CMAKE_CURRENT_BINARY_DIR}/tdluaConfigVersion.cmake"
    VERSION "${PROJECT_VERSION}"
    COMPATIBILITY SameMajorVersion
)

install(TARGETS tdlua
    EXPORT TDLuaTargets
    LIBRARY DESTINATION "${TDLUA_LUA_MODULE_DIR}"
    RUNTIME DESTINATION "${TDLUA_LUA_MODULE_DIR}"
)
install(EXPORT TDLuaTargets
    FILE TDLuaTargets.cmake
    NAMESPACE TDLua::
    DESTINATION "${CMAKE_INSTALL_LIBDIR}/cmake/tdlua"
)
install(FILES
    "${CMAKE_CURRENT_BINARY_DIR}/tdluaConfig.cmake"
    "${CMAKE_CURRENT_BINARY_DIR}/tdluaConfigVersion.cmake"
    DESTINATION "${CMAKE_INSTALL_LIBDIR}/cmake/tdlua"
)
# The readiness C ABI is a supported external surface. Its header is standalone
# (no Lua or TDLib includes) and ships with the module, so a C or C++ host can
# compile against an installed package. The symbols stay inside the module:
# there is no separate library to install or link.
install(FILES "${CMAKE_CURRENT_SOURCE_DIR}/include/tdlua/host/readiness_c.h"
    DESTINATION "${CMAKE_INSTALL_INCLUDEDIR}/tdlua/host")
install(FILES "${CMAKE_CURRENT_SOURCE_DIR}/LICENSE"
    DESTINATION "${CMAKE_INSTALL_DATADIR}/licenses/tdlua")
# TDLib ends up inside the module for both backends: statically from the bundle
# with TDLUA_BUNDLED_TDLIB=ON, and statically from an external Td package with
# TDLUA_BUNDLED_TDLIB=OFF. Its license therefore ships with every install, and
# the text is taken from the pinned submodule so the copy always describes the
# TDLib that is linked.
#
# A tree without td/ is legitimate for a build against a prebuilt Td (the CI
# matrix does exactly that), so a missing file is a warning here rather than an
# error. The release workflow requires the submodule and refuses to assemble a
# payload whose install has no TDLib-LICENSE_1_0.txt, which is where the license
# is not optional.
set(TDLUA_TDLIB_LICENSE_FILE "${CMAKE_CURRENT_SOURCE_DIR}/td/LICENSE_1_0.txt"
    CACHE FILEPATH "Boost license text of the TDLib linked into the module")
if(EXISTS "${TDLUA_TDLIB_LICENSE_FILE}")
  install(FILES "${TDLUA_TDLIB_LICENSE_FILE}"
      DESTINATION "${CMAKE_INSTALL_DATADIR}/licenses/tdlua"
      RENAME "TDLib-LICENSE_1_0.txt")
else()
  message(WARNING
    "TDLib license not found at ${TDLUA_TDLIB_LICENSE_FILE}: this install will "
    "not ship TDLib-LICENSE_1_0.txt. Initialize the pinned submodule with "
    "'git submodule update --init td', or pass "
    "-DTDLUA_TDLIB_LICENSE_FILE=<path to LICENSE_1_0.txt> when linking an "
    "external Td with TDLUA_BUNDLED_TDLIB=OFF.")
endif()

# The Linux x86_64 Lua 5.5 modules link the pinned Lua 5.5.0 runtime
# statically, so the Lua notice must travel with the module. Installing it for
# every build is harmless and keeps a source/LuaRocks install compliant.
install(FILES "${CMAKE_CURRENT_SOURCE_DIR}/third-party/Lua-5.5.txt"
    DESTINATION "${CMAKE_INSTALL_DATADIR}/licenses/tdlua")

if(TDLUA_BUILD_TESTS)
    enable_testing()
    add_executable(tdlua_core_anchor_ownership_test "tests/core_anchor_ownership_test.cpp")
    target_compile_definitions(tdlua_core_anchor_ownership_test PRIVATE TDLUA_TESTING)
    target_include_directories(tdlua_core_anchor_ownership_test PRIVATE
        ${LUA_INCLUDE_DIRS} "${CMAKE_CURRENT_SOURCE_DIR}/include" "${CMAKE_CURRENT_SOURCE_DIR}/src")
    target_link_libraries(tdlua_core_anchor_ownership_test PRIVATE
        ${LUA_LIBRARIES} tdlua_lua_runtime)
    target_compile_features(tdlua_core_anchor_ownership_test PRIVATE cxx_std_11)
    tdlua_enable_sanitizers(tdlua_core_anchor_ownership_test)
    add_test(NAME tdlua_core_anchor_ownership COMMAND tdlua_core_anchor_ownership_test)
    add_executable(tdlua_managed_routing_oom_test "tests/managed_routing_oom_test.cpp")
    target_compile_definitions(tdlua_managed_routing_oom_test PRIVATE TDLUA_TESTING)
    target_include_directories(tdlua_managed_routing_oom_test PRIVATE
        ${LUA_INCLUDE_DIRS} "${CMAKE_CURRENT_SOURCE_DIR}/include")
    target_link_libraries(tdlua_managed_routing_oom_test PRIVATE
        ${LUA_LIBRARIES} tdlua_lua_runtime)
    target_compile_features(tdlua_managed_routing_oom_test PRIVATE cxx_std_11)
    tdlua_enable_sanitizers(tdlua_managed_routing_oom_test)
    add_test(NAME tdlua_managed_routing_oom COMMAND tdlua_managed_routing_oom_test)
    add_executable(tdlua_failure_atomicity_test
        "tests/failure_atomicity_test.cpp")
    target_compile_definitions(tdlua_failure_atomicity_test PRIVATE TDLUA_TESTING)
    target_include_directories(tdlua_failure_atomicity_test PRIVATE
        ${LUA_INCLUDE_DIRS} "${CMAKE_CURRENT_SOURCE_DIR}/include")
    target_link_libraries(tdlua_failure_atomicity_test PRIVATE
        ${LUA_LIBRARIES} tdlua_lua_runtime)
    target_compile_features(tdlua_failure_atomicity_test PRIVATE cxx_std_11)
    tdlua_enable_sanitizers(tdlua_failure_atomicity_test)
    add_test(NAME tdlua_failure_atomicity
        COMMAND tdlua_failure_atomicity_test)
    add_executable(tdlua_managed_metatable_oom_test
        "tests/managed_metatable_oom_test.cpp")
    target_compile_definitions(tdlua_managed_metatable_oom_test PRIVATE TDLUA_TESTING)
    target_include_directories(tdlua_managed_metatable_oom_test PRIVATE
        ${LUA_INCLUDE_DIRS} "${CMAKE_CURRENT_SOURCE_DIR}/include")
    target_link_libraries(tdlua_managed_metatable_oom_test PRIVATE
        ${LUA_LIBRARIES} tdlua_lua_runtime)
    target_compile_features(tdlua_managed_metatable_oom_test PRIVATE cxx_std_11)
    tdlua_enable_sanitizers(tdlua_managed_metatable_oom_test)
    add_test(NAME tdlua_managed_metatable_oom
        COMMAND tdlua_managed_metatable_oom_test)
    add_executable(tdlua_json_push_oom_test
        "tests/json_push_oom_test.cpp" "src/common/lua_json.cpp")
    target_include_directories(tdlua_json_push_oom_test PRIVATE
        ${LUA_INCLUDE_DIRS} "${CMAKE_CURRENT_SOURCE_DIR}/include")
    target_link_libraries(tdlua_json_push_oom_test PRIVATE
        ${LUA_LIBRARIES} tdlua_lua_runtime)
    target_compile_features(tdlua_json_push_oom_test PRIVATE cxx_std_11)
    tdlua_enable_sanitizers(tdlua_json_push_oom_test)
    add_test(NAME tdlua_json_push_oom COMMAND tdlua_json_push_oom_test)
    add_executable(tdlua_client_pump_test "tests/client_pump_test.cpp")
    target_include_directories(tdlua_client_pump_test PRIVATE
        ${LUA_INCLUDE_DIRS} "${CMAKE_CURRENT_SOURCE_DIR}/include")
    target_link_libraries(tdlua_client_pump_test PRIVATE
        ${LUA_LIBRARIES} tdlua_lua_runtime)
    target_compile_features(tdlua_client_pump_test PRIVATE cxx_std_11)
    if(MSVC)
        target_compile_options(tdlua_client_pump_test PRIVATE /W4)
    else()
        target_compile_options(tdlua_client_pump_test PRIVATE -Wall -Wextra -Wpedantic)
    endif()
    tdlua_enable_sanitizers(tdlua_client_pump_test)
    add_test(NAME tdlua_client_pump COMMAND tdlua_client_pump_test)

    add_executable(tdlua_lua_protected_test "tests/lua_protected_test.cpp")
    target_include_directories(tdlua_lua_protected_test PRIVATE
        ${LUA_INCLUDE_DIRS} "${CMAKE_CURRENT_SOURCE_DIR}/include")
    target_link_libraries(tdlua_lua_protected_test PRIVATE
        ${LUA_LIBRARIES} tdlua_lua_runtime Threads::Threads)
    target_compile_features(tdlua_lua_protected_test PRIVATE cxx_std_11)
    target_compile_definitions(tdlua_lua_protected_test PRIVATE TDLUA_TESTING)
    tdlua_enable_sanitizers(tdlua_lua_protected_test)
    add_test(NAME tdlua_lua_protected COMMAND tdlua_lua_protected_test)

    if(_tdlua_backend STREQUAL "json" OR _tdlua_backend STREQUAL "native")
        add_executable(tdlua_shutdown_admission_test "tests/shutdown_admission_test.cpp")
        target_include_directories(tdlua_shutdown_admission_test PRIVATE
            ${LUA_INCLUDE_DIRS} "${CMAKE_CURRENT_SOURCE_DIR}/include")
        target_link_libraries(tdlua_shutdown_admission_test PRIVATE
            ${LUA_LIBRARIES} tdlua_lua_runtime ${CMAKE_DL_LIBS})
        target_compile_features(tdlua_shutdown_admission_test PRIVATE cxx_std_11)
        tdlua_enable_sanitizers(tdlua_shutdown_admission_test)
        add_test(NAME tdlua_shutdown_admission COMMAND tdlua_shutdown_admission_test
            "$<TARGET_FILE_DIR:tdlua>" ${_tdlua_backend})
        add_executable(tdlua_receiver_runtime_test tests/receiver_runtime_test.cpp)
        target_include_directories(tdlua_receiver_runtime_test PRIVATE
            "${CMAKE_CURRENT_SOURCE_DIR}/include")
        target_link_libraries(tdlua_receiver_runtime_test PRIVATE Threads::Threads)
        target_compile_definitions(tdlua_receiver_runtime_test PRIVATE TDLUA_TESTING)
        set_target_properties(tdlua_receiver_runtime_test PROPERTIES
            CXX_STANDARD 11
            CXX_STANDARD_REQUIRED YES)
        tdlua_enable_sanitizers(tdlua_receiver_runtime_test)
        add_test(NAME tdlua_receiver_runtime COMMAND tdlua_receiver_runtime_test)
        add_test(NAME tdlua_receiver_generic_fifo_metadata
            COMMAND tdlua_receiver_runtime_test --generic-fifo-metadata-only)

        add_executable(tdlua_readiness_watch_test tests/readiness_watch_test.cpp)
        target_include_directories(tdlua_readiness_watch_test PRIVATE
            "${CMAKE_CURRENT_SOURCE_DIR}/include")
        target_link_libraries(tdlua_readiness_watch_test PRIVATE Threads::Threads)
        target_compile_definitions(tdlua_readiness_watch_test PRIVATE TDLUA_TESTING)
        set_target_properties(tdlua_readiness_watch_test PROPERTIES
            CXX_STANDARD 11
            CXX_STANDARD_REQUIRED YES)
        tdlua_enable_sanitizers(tdlua_readiness_watch_test)
        add_test(NAME tdlua_readiness_watch COMMAND tdlua_readiness_watch_test)
        set_tests_properties(tdlua_readiness_watch PROPERTIES TIMEOUT 60)

        add_executable(tdlua_readiness_watch_oom_test
            tests/readiness_watch_oom_test.cpp)
        target_include_directories(tdlua_readiness_watch_oom_test PRIVATE
            "${CMAKE_CURRENT_SOURCE_DIR}/include")
        target_link_libraries(tdlua_readiness_watch_oom_test PRIVATE
            Threads::Threads)
        target_compile_definitions(tdlua_readiness_watch_oom_test PRIVATE
            TDLUA_TESTING)
        set_target_properties(tdlua_readiness_watch_oom_test PROPERTIES
            CXX_STANDARD 11
            CXX_STANDARD_REQUIRED YES)
        add_test(NAME tdlua_readiness_watch_oom
            COMMAND tdlua_readiness_watch_oom_test)
        set_tests_properties(tdlua_readiness_watch_oom PROPERTIES TIMEOUT 60)

        add_executable(tdlua_readiness_core_test tests/readiness_core_test.cpp)
        target_include_directories(tdlua_readiness_core_test PRIVATE
            "${CMAKE_CURRENT_SOURCE_DIR}/include")
        target_link_libraries(tdlua_readiness_core_test PRIVATE Threads::Threads)
        target_compile_definitions(tdlua_readiness_core_test PRIVATE TDLUA_TESTING)
        set_target_properties(tdlua_readiness_core_test PROPERTIES
            CXX_STANDARD 11
            CXX_STANDARD_REQUIRED YES)
        tdlua_enable_sanitizers(tdlua_readiness_core_test)
        add_test(NAME tdlua_readiness_core COMMAND tdlua_readiness_core_test)
        set_tests_properties(tdlua_readiness_core PROPERTIES TIMEOUT 300)

        add_executable(tdlua_readiness_buffering_test
            tests/readiness_buffering_test.cpp)
        target_include_directories(tdlua_readiness_buffering_test PRIVATE
            "${CMAKE_CURRENT_SOURCE_DIR}/include")
        target_link_libraries(tdlua_readiness_buffering_test PRIVATE Threads::Threads)
        target_compile_definitions(tdlua_readiness_buffering_test PRIVATE
            TDLUA_TESTING)
        set_target_properties(tdlua_readiness_buffering_test PROPERTIES
            CXX_STANDARD 11
            CXX_STANDARD_REQUIRED YES)
        tdlua_enable_sanitizers(tdlua_readiness_buffering_test)
        add_test(NAME tdlua_readiness_buffering
            COMMAND tdlua_readiness_buffering_test)
        set_tests_properties(tdlua_readiness_buffering PROPERTIES TIMEOUT 120)

        add_executable(tdlua_readiness_handler_only_test
            tests/readiness_handler_only_test.cpp)
        target_include_directories(tdlua_readiness_handler_only_test PRIVATE
            "${CMAKE_CURRENT_SOURCE_DIR}/include")
        target_link_libraries(tdlua_readiness_handler_only_test PRIVATE
            Threads::Threads)
        target_compile_definitions(tdlua_readiness_handler_only_test PRIVATE
            TDLUA_TESTING)
        set_target_properties(tdlua_readiness_handler_only_test PROPERTIES
            CXX_STANDARD 11
            CXX_STANDARD_REQUIRED YES)
        tdlua_enable_sanitizers(tdlua_readiness_handler_only_test)
        add_test(NAME tdlua_readiness_handler_only
            COMMAND tdlua_readiness_handler_only_test)
        set_tests_properties(tdlua_readiness_handler_only PROPERTIES TIMEOUT 120)

        add_executable(tdlua_readiness_deadline_test
            tests/readiness_deadline_test.cpp)
        target_include_directories(tdlua_readiness_deadline_test PRIVATE
            ${LUA_INCLUDE_DIRS} "${CMAKE_CURRENT_SOURCE_DIR}/include")
        target_link_libraries(tdlua_readiness_deadline_test PRIVATE ${LUA_LIBRARIES})
        target_compile_features(tdlua_readiness_deadline_test PRIVATE cxx_std_11)
        tdlua_enable_sanitizers(tdlua_readiness_deadline_test)
        add_test(NAME tdlua_readiness_deadline
            COMMAND tdlua_readiness_deadline_test)
        set_tests_properties(tdlua_readiness_deadline PROPERTIES TIMEOUT 60)

        add_executable(tdlua_backend_readiness_test tests/backend_readiness_test.cpp)
        target_include_directories(tdlua_backend_readiness_test PRIVATE
            ${LUA_INCLUDE_DIRS}
            "${CMAKE_CURRENT_SOURCE_DIR}/include"
            "${CMAKE_CURRENT_SOURCE_DIR}/src")
        target_compile_definitions(tdlua_backend_readiness_test PRIVATE
            TDLUA_TESTING)
        if(_tdlua_backend STREQUAL "json")
            target_compile_definitions(tdlua_backend_readiness_test PRIVATE
                TDLUA_TEST_BACKEND_JSON)
        else()
            target_compile_definitions(tdlua_backend_readiness_test PRIVATE
                TDLUA_TEST_BACKEND_NATIVE)
            target_include_directories(tdlua_backend_readiness_test PRIVATE
                "${TDLUA_NATIVE_GENERATED_DIR}"
                "${_tdlua_native_td_include_dirs}"
                "${CMAKE_CURRENT_SOURCE_DIR}/td")
        endif()
        target_link_libraries(tdlua_backend_readiness_test PRIVATE
            tdlua ${LUA_LIBRARIES} Threads::Threads)
        target_compile_features(tdlua_backend_readiness_test PRIVATE cxx_std_11)
        tdlua_enable_sanitizers(tdlua_backend_readiness_test)
        add_test(NAME tdlua_backend_readiness
            COMMAND tdlua_backend_readiness_test)
        set_tests_properties(tdlua_backend_readiness PROPERTIES TIMEOUT 300)

        add_executable(tdlua_internal_route_test tests/internal_route_test.cpp)
        target_include_directories(tdlua_internal_route_test PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/include")
        target_compile_features(tdlua_internal_route_test PRIVATE cxx_std_11)
        target_link_libraries(tdlua_internal_route_test PRIVATE Threads::Threads)
        tdlua_enable_sanitizers(tdlua_internal_route_test)
        add_test(NAME tdlua_internal_route COMMAND tdlua_internal_route_test)
        set_tests_properties(tdlua_internal_route PROPERTIES TIMEOUT 15)

        if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
            add_executable(tdlua_internal_route_backend_test tests/internal_route_backend_test.cpp)
            target_include_directories(tdlua_internal_route_backend_test PRIVATE
                ${LUA_INCLUDE_DIRS} "${CMAKE_CURRENT_SOURCE_DIR}/include")
            target_compile_definitions(tdlua_internal_route_backend_test PRIVATE TDLUA_TESTING)
            if(_tdlua_backend STREQUAL "json")
                target_compile_definitions(tdlua_internal_route_backend_test PRIVATE TDLUA_TEST_BACKEND_JSON)
            else()
                target_compile_features(tdlua_internal_route_backend_test PRIVATE cxx_std_23)
                target_include_directories(tdlua_internal_route_backend_test PRIVATE
                    "${TDLUA_NATIVE_GENERATED_DIR}" "${_tdlua_native_td_include_dirs}"
                    "${CMAKE_CURRENT_SOURCE_DIR}/td")
            endif()
            target_link_libraries(tdlua_internal_route_backend_test PRIVATE
                tdlua ${LUA_LIBRARIES} Threads::Threads)
            tdlua_enable_sanitizers(tdlua_internal_route_backend_test)
            add_test(NAME tdlua_internal_route_backend COMMAND tdlua_internal_route_backend_test)
            set_tests_properties(tdlua_internal_route_backend PROPERTIES TIMEOUT 25)
        endif()

        # Pure C test: it includes only the host header, Lua and the test-only
        # fake source hook, so it proves the ABI is usable without C++.
        add_executable(tdlua_readiness_c_abi_test tests/readiness_c_abi_test.c)
        target_include_directories(tdlua_readiness_c_abi_test PRIVATE
            ${LUA_INCLUDE_DIRS}
            "${CMAKE_CURRENT_SOURCE_DIR}/include")
        if(_tdlua_backend STREQUAL "json")
            target_compile_definitions(tdlua_readiness_c_abi_test PRIVATE
                TDLUA_TESTING TDLUA_TEST_BACKEND_JSON)
        else()
            target_compile_definitions(tdlua_readiness_c_abi_test PRIVATE
                TDLUA_TESTING TDLUA_TEST_BACKEND_NATIVE)
        endif()
        target_link_libraries(tdlua_readiness_c_abi_test PRIVATE
            tdlua ${LUA_LIBRARIES} Threads::Threads)
        target_compile_features(tdlua_readiness_c_abi_test PRIVATE c_std_11)
        tdlua_enable_sanitizers(tdlua_readiness_c_abi_test)
        add_test(NAME tdlua_readiness_c_abi
            COMMAND tdlua_readiness_c_abi_test)
        set_tests_properties(tdlua_readiness_c_abi PROPERTIES TIMEOUT 300)

        if(TDLUA_BUILD_LIBUV_POC)
            find_package(PkgConfig REQUIRED)
            pkg_check_modules(TDLUA_LIBUV REQUIRED IMPORTED_TARGET libuv)
            add_executable(tdlua_libuv_readiness_poc
                tests/libuv_readiness_poc.c)
            target_include_directories(tdlua_libuv_readiness_poc PRIVATE
                ${LUA_INCLUDE_DIRS}
                "${CMAKE_CURRENT_SOURCE_DIR}/include")
            if(_tdlua_backend STREQUAL "json")
                target_compile_definitions(tdlua_libuv_readiness_poc PRIVATE
                    TDLUA_TEST_BACKEND_JSON)
            else()
                target_compile_definitions(tdlua_libuv_readiness_poc PRIVATE
                    TDLUA_TEST_BACKEND_NATIVE)
            endif()
            target_link_libraries(tdlua_libuv_readiness_poc PRIVATE
                tdlua ${LUA_LIBRARIES} PkgConfig::TDLUA_LIBUV
                Threads::Threads)
            target_compile_features(tdlua_libuv_readiness_poc PRIVATE c_std_11)
            tdlua_enable_sanitizers(tdlua_libuv_readiness_poc)
            add_test(NAME tdlua_libuv_readiness_poc
                COMMAND tdlua_libuv_readiness_poc)
            set_tests_properties(tdlua_libuv_readiness_poc PROPERTIES TIMEOUT 60)
        endif()

        if(TDLUA_BUILD_BENCHMARK)
            add_executable(tdlua_readiness_benchmark
                tests/readiness_benchmark.cpp)
            target_include_directories(tdlua_readiness_benchmark PRIVATE
                ${LUA_INCLUDE_DIRS}
                "${CMAKE_CURRENT_SOURCE_DIR}/include"
                "${CMAKE_CURRENT_SOURCE_DIR}/src")
            target_compile_definitions(tdlua_readiness_benchmark PRIVATE
                TDLUA_TESTING)
            target_link_libraries(tdlua_readiness_benchmark PRIVATE
                tdlua ${LUA_LIBRARIES} Threads::Threads)
            target_compile_features(tdlua_readiness_benchmark PRIVATE
                cxx_std_11)
        endif()

        if(TDLUA_BUILD_CABI_REAL_HOST)
            # Real TDLib through the C ABI, no FakeSource and no test hook.
            add_executable(tdlua_cabi_real_host_test
                tests/cabi_real_host_test.cpp)
            target_include_directories(tdlua_cabi_real_host_test PRIVATE
                ${LUA_INCLUDE_DIRS}
                "${CMAKE_CURRENT_SOURCE_DIR}/include")
            target_link_libraries(tdlua_cabi_real_host_test PRIVATE
                tdlua ${LUA_LIBRARIES} Threads::Threads)
            target_compile_features(tdlua_cabi_real_host_test PRIVATE
                cxx_std_11)
            tdlua_enable_sanitizers(tdlua_cabi_real_host_test)
            add_test(NAME tdlua_cabi_real_host
                COMMAND tdlua_cabi_real_host_test)
            set_tests_properties(tdlua_cabi_real_host PROPERTIES TIMEOUT 30)
        endif()

        if(TDLUA_BUILD_CQUEUES_TEST)
            # Opt-in: cqueues is not a production or default-test dependency.
            # The launcher embeds Lua, registers the C ABI bridge and runs the
            # pure-Lua pollable adapter scenarios.
            add_executable(tdlua_cqueues_readiness_test
                tests/cqueues_readiness_test.cpp)
            target_include_directories(tdlua_cqueues_readiness_test PRIVATE
                ${LUA_INCLUDE_DIRS}
                "${CMAKE_CURRENT_SOURCE_DIR}/include"
                "${CMAKE_CURRENT_SOURCE_DIR}/src")
            target_link_libraries(tdlua_cqueues_readiness_test PRIVATE
                ${LUA_LIBRARIES} Threads::Threads ${CMAKE_DL_LIBS})
            target_compile_features(tdlua_cqueues_readiness_test PRIVATE
                cxx_std_11)
            tdlua_enable_sanitizers(tdlua_cqueues_readiness_test)
            add_test(NAME tdlua_cqueues_readiness
                COMMAND tdlua_cqueues_readiness_test
                    "${CMAKE_CURRENT_SOURCE_DIR}/tests/cqueues_readiness_adapter.lua"
                    "${CMAKE_CURRENT_SOURCE_DIR}/tests/cqueues_readiness_test.lua")
            if(TDLUA_CQUEUES_PREFIX)
                set_tests_properties(tdlua_cqueues_readiness PROPERTIES
                    ENVIRONMENT "TDLUA_CQUEUES_PREFIX=${TDLUA_CQUEUES_PREFIX}")
            endif()
            set_tests_properties(tdlua_cqueues_readiness PROPERTIES TIMEOUT 120)
        endif()

        if(WIN32)
            # WakeTarget uses Winsock on Windows. The module and every test
            # that instantiates the readiness view need Ws2_32 explicitly.
            foreach(_tdlua_readiness_target
                    tdlua
                    tdlua_readiness_watch_test
                    tdlua_readiness_watch_oom_test
                    tdlua_readiness_core_test
                    tdlua_readiness_buffering_test
                    tdlua_readiness_handler_only_test
                    tdlua_cqueues_readiness_test
                    tdlua_backend_readiness_test)
                if(TARGET ${_tdlua_readiness_target})
                    target_link_libraries(${_tdlua_readiness_target} PRIVATE Ws2_32)
                endif()
            endforeach()
        endif()

        add_executable(tdlua_receiver_lifecycle_ownership_test
            tests/receiver_lifecycle_ownership_test.cpp)
        target_include_directories(tdlua_receiver_lifecycle_ownership_test PRIVATE
            "${CMAKE_CURRENT_SOURCE_DIR}/include")
        target_link_libraries(tdlua_receiver_lifecycle_ownership_test PRIVATE
            Threads::Threads)
        target_compile_definitions(tdlua_receiver_lifecycle_ownership_test PRIVATE
            TDLUA_TESTING)
        set_target_properties(tdlua_receiver_lifecycle_ownership_test PROPERTIES
            CXX_STANDARD 11
            CXX_STANDARD_REQUIRED YES)
        tdlua_enable_sanitizers(tdlua_receiver_lifecycle_ownership_test)
        add_test(NAME tdlua_receiver_lifecycle_ownership
            COMMAND tdlua_receiver_lifecycle_ownership_test)

        add_executable(tdlua_failure_cleanup_phases_test
            tests/failure_cleanup_phases_test.cpp)
        target_include_directories(tdlua_failure_cleanup_phases_test PRIVATE
            "${CMAKE_CURRENT_SOURCE_DIR}/include")
        target_link_libraries(tdlua_failure_cleanup_phases_test PRIVATE
            Threads::Threads)
        target_compile_definitions(tdlua_failure_cleanup_phases_test PRIVATE
            TDLUA_TESTING)
        set_target_properties(tdlua_failure_cleanup_phases_test PROPERTIES
            CXX_STANDARD 11
            CXX_STANDARD_REQUIRED YES)
        tdlua_enable_sanitizers(tdlua_failure_cleanup_phases_test)
        add_test(NAME tdlua_failure_cleanup_phases
            COMMAND tdlua_failure_cleanup_phases_test)

        add_executable(tdlua_buffering_accounting_test
            tests/buffering_accounting_test.cpp)
        target_include_directories(tdlua_buffering_accounting_test PRIVATE
            ${LUA_INCLUDE_DIRS} "${CMAKE_CURRENT_SOURCE_DIR}/include")
        target_link_libraries(tdlua_buffering_accounting_test PRIVATE
            ${LUA_LIBRARIES} tdlua_lua_runtime Threads::Threads)
        if(WIN32)
            target_link_libraries(tdlua_buffering_accounting_test PRIVATE Psapi)
        endif()
        target_compile_definitions(tdlua_buffering_accounting_test PRIVATE
            TDLUA_TESTING)
        target_compile_features(tdlua_buffering_accounting_test PRIVATE cxx_std_11)
        tdlua_enable_sanitizers(tdlua_buffering_accounting_test)
        add_test(NAME tdlua_buffering_accounting
            COMMAND tdlua_buffering_accounting_test 10000)
        set_tests_properties(tdlua_buffering_accounting PROPERTIES TIMEOUT 120)

        add_executable(tdlua_scheduler_concurrency_test
            tests/scheduler_concurrency_test.cpp)
        target_include_directories(tdlua_scheduler_concurrency_test PRIVATE
            ${LUA_INCLUDE_DIRS} "${CMAKE_CURRENT_SOURCE_DIR}/include")
        target_link_libraries(tdlua_scheduler_concurrency_test PRIVATE
            ${LUA_LIBRARIES} tdlua_lua_runtime Threads::Threads)
        target_compile_definitions(tdlua_scheduler_concurrency_test PRIVATE
            TDLUA_TESTING)
        target_compile_features(tdlua_scheduler_concurrency_test PRIVATE cxx_std_11)
        tdlua_enable_sanitizers(tdlua_scheduler_concurrency_test)
        add_test(NAME tdlua_scheduler_concurrency
            COMMAND tdlua_scheduler_concurrency_test)
        set_tests_properties(tdlua_scheduler_concurrency PROPERTIES TIMEOUT 60)

        add_executable(tdlua_retention_policy_poc_test
            tests/retention_policy_poc_test.cpp)
        target_compile_features(tdlua_retention_policy_poc_test PRIVATE cxx_std_11)
        tdlua_enable_sanitizers(tdlua_retention_policy_poc_test)
        add_test(NAME tdlua_retention_policy_poc
            COMMAND tdlua_retention_policy_poc_test)
    endif()
    target_compile_definitions(tdlua PRIVATE TDLUA_TESTING)
    if(MINGW)
        # Fake-client tests link against test-only C++ hooks in the DLL. GNU
        # ld for PE/COFF needs an explicit export-all flag for those symbols.
        # Keep it confined to this TDLUA_TESTING build.
        target_link_options(tdlua PRIVATE -Wl,--export-all-symbols)
    elseif(MSVC)
        # The test executables discover TDLUA_TESTING hooks through the DLL's
        # import library or GetProcAddress. Export them only in test builds;
        # production DLLs retain the explicit luaopen_tdlua export alone.
        set_target_properties(tdlua PROPERTIES WINDOWS_EXPORT_ALL_SYMBOLS ON)
    endif()
    add_executable(tdlua_codec_test
        "tests/codec_test.cpp"
        "src/common/lua_json.cpp"
    )
    target_include_directories(tdlua_codec_test PRIVATE
        ${LUA_INCLUDE_DIRS}
        "${CMAKE_CURRENT_SOURCE_DIR}/include"
    )
    target_link_libraries(tdlua_codec_test PRIVATE ${LUA_LIBRARIES})
    tdlua_enable_sanitizers(tdlua_codec_test)
    set_property(TARGET tdlua_codec_test PROPERTY CXX_STANDARD 11)
    add_test(NAME tdlua_codec COMMAND tdlua_codec_test)

    if(NOT TDLUA_USE_LUA51_CONTINUATION)
        add_executable(tdlua_managed_adapter_test "tests/managed_adapter_test.cpp")
        target_include_directories(tdlua_managed_adapter_test PRIVATE
            ${LUA_INCLUDE_DIRS} "${CMAKE_CURRENT_SOURCE_DIR}/include")
        target_link_libraries(tdlua_managed_adapter_test PRIVATE ${LUA_LIBRARIES})
        target_compile_features(tdlua_managed_adapter_test PRIVATE cxx_std_11)
        target_compile_definitions(tdlua_managed_adapter_test PRIVATE TDLUA_TESTING)
        tdlua_enable_sanitizers(tdlua_managed_adapter_test)
        add_test(NAME tdlua_managed_adapter COMMAND tdlua_managed_adapter_test)
        if(TDLUA_USE_LUAJIT_CONTINUATION)
            add_test(NAME tdlua_managed_adapter_jit_off COMMAND tdlua_managed_adapter_test --jit-off)

            add_executable(tdlua_managed_cache_test "tests/managed_cache_test.cpp")
            target_include_directories(tdlua_managed_cache_test PRIVATE
                ${LUA_INCLUDE_DIRS} "${CMAKE_CURRENT_SOURCE_DIR}/include"
                "${CMAKE_CURRENT_SOURCE_DIR}/src")
            target_link_libraries(tdlua_managed_cache_test PRIVATE tdlua ${LUA_LIBRARIES})
            target_compile_features(tdlua_managed_cache_test PRIVATE cxx_std_11)
            target_compile_definitions(tdlua_managed_cache_test PRIVATE TDLUA_TESTING)
            tdlua_enable_sanitizers(tdlua_managed_cache_test)
            add_test(NAME tdlua_managed_cache COMMAND tdlua_managed_cache_test)
            add_test(NAME tdlua_managed_cache_jit_off
                COMMAND tdlua_managed_cache_test --jit-off)
        endif()

        add_executable(tdlua_common_router_test "tests/common_router_test.cpp")
        target_include_directories(tdlua_common_router_test PRIVATE
            ${LUA_INCLUDE_DIRS} "${CMAKE_CURRENT_SOURCE_DIR}/include")
        target_link_libraries(tdlua_common_router_test PRIVATE ${LUA_LIBRARIES})
        target_compile_features(tdlua_common_router_test PRIVATE cxx_std_11)
        tdlua_enable_sanitizers(tdlua_common_router_test)
        add_test(NAME tdlua_common_router COMMAND tdlua_common_router_test)

        add_executable(tdlua_local_future_completion_test
            "tests/local_future_completion_test.cpp")
        target_include_directories(tdlua_local_future_completion_test PRIVATE
            ${LUA_INCLUDE_DIRS} "${CMAKE_CURRENT_SOURCE_DIR}/include")
        target_link_libraries(tdlua_local_future_completion_test PRIVATE
            ${LUA_LIBRARIES})
        target_compile_features(tdlua_local_future_completion_test PRIVATE
            cxx_std_11)
        tdlua_enable_sanitizers(tdlua_local_future_completion_test)
        add_test(NAME tdlua_local_future_completion
            COMMAND tdlua_local_future_completion_test)

        add_executable(tdlua_sync_execute_owner_error_test
            "tests/sync_execute_owner_error_test.cpp")
        target_include_directories(tdlua_sync_execute_owner_error_test PRIVATE
            ${LUA_INCLUDE_DIRS} "${CMAKE_CURRENT_SOURCE_DIR}/include"
            "${CMAKE_CURRENT_SOURCE_DIR}/src")
        target_compile_definitions(tdlua_sync_execute_owner_error_test PRIVATE
            TDLUA_TESTING)
        if(_tdlua_backend STREQUAL "native")
            target_compile_definitions(tdlua_sync_execute_owner_error_test
                PRIVATE TDLUA_TEST_BACKEND_NATIVE)
        else()
            target_compile_definitions(tdlua_sync_execute_owner_error_test
                PRIVATE TDLUA_TEST_BACKEND_JSON)
        endif()
        target_link_libraries(tdlua_sync_execute_owner_error_test PRIVATE
            tdlua ${LUA_LIBRARIES})
        if(TDLUA_FAST_PATH_DISABLED OR TDLUA_DISABLE_SYNC_FAST_PATH)
            target_compile_definitions(tdlua_sync_execute_owner_error_test
                PRIVATE TDLUA_DISABLE_SYNC_FAST_PATH)
        endif()
        target_compile_features(tdlua_sync_execute_owner_error_test PRIVATE
            cxx_std_11)
        tdlua_enable_sanitizers(tdlua_sync_execute_owner_error_test)
        add_test(NAME tdlua_sync_execute_owner_error
            COMMAND tdlua_sync_execute_owner_error_test)
        set_tests_properties(tdlua_sync_execute_owner_error PROPERTIES
            SKIP_RETURN_CODE 77)
        if(TDLUA_ENABLE_SANITIZERS)
            # The test links the real JSON runtime, whose TDLib worker leaves
            # a known thread-local string at process exit. ASan still checks
            # this test; only LeakSanitizer's process-exit scan is disabled.
            set_tests_properties(tdlua_sync_execute_owner_error PROPERTIES
                ENVIRONMENT "ASAN_OPTIONS=detect_leaks=0")
        endif()

        add_executable(tdlua_hardening_common_test "tests/hardening_common_test.cpp")
        target_include_directories(tdlua_hardening_common_test PRIVATE
            ${LUA_INCLUDE_DIRS} "${CMAKE_CURRENT_SOURCE_DIR}/include")
        target_link_libraries(tdlua_hardening_common_test PRIVATE ${LUA_LIBRARIES})
        target_compile_features(tdlua_hardening_common_test PRIVATE cxx_std_11)
        tdlua_enable_sanitizers(tdlua_hardening_common_test)
        add_test(NAME tdlua_hardening_common COMMAND tdlua_hardening_common_test)

        add_executable(tdlua_managed_driver_test
            "tests/managed_driver_test.cpp"
        )
        target_include_directories(tdlua_managed_driver_test PRIVATE
            ${LUA_INCLUDE_DIRS} "${CMAKE_CURRENT_SOURCE_DIR}/include")
        target_link_libraries(tdlua_managed_driver_test PRIVATE ${LUA_LIBRARIES})
        target_compile_features(tdlua_managed_driver_test PRIVATE cxx_std_11)
        tdlua_enable_sanitizers(tdlua_managed_driver_test)
        add_test(NAME tdlua_managed_driver_common
            COMMAND tdlua_managed_driver_test
        )
    endif()

    # P2.1 completion observers: production regressions and the R2
    # diagnostic probes. All probes use only TDLUA_TESTING seams.
    add_executable(tdlua_p21_completion_test
        "tests/p21/p21_completion_test.cpp")
    target_include_directories(tdlua_p21_completion_test PRIVATE
        ${LUA_INCLUDE_DIRS} "${CMAKE_CURRENT_SOURCE_DIR}/include")
    target_link_libraries(tdlua_p21_completion_test PRIVATE ${LUA_LIBRARIES})
    target_compile_features(tdlua_p21_completion_test PRIVATE cxx_std_11)
    target_compile_definitions(tdlua_p21_completion_test PRIVATE TDLUA_TESTING)
    if(TDLUA_USE_LUA51_CONTINUATION)
        target_compile_definitions(tdlua_p21_completion_test PRIVATE
            TDLUA_USE_LUA51_CONTINUATION)
    endif()
    if(TDLUA_USE_LUAJIT_CONTINUATION)
        target_compile_definitions(tdlua_p21_completion_test PRIVATE
            TDLUA_USE_LUAJIT_CONTINUATION)
    endif()
    tdlua_enable_sanitizers(tdlua_p21_completion_test)
    add_test(NAME tdlua_p21_completion COMMAND tdlua_p21_completion_test)

    add_executable(tdlua_p21_lua_close_sentinel
        "tests/p21/lua_close_sentinel.cpp")
    target_include_directories(tdlua_p21_lua_close_sentinel PRIVATE
        ${LUA_INCLUDE_DIRS} "${CMAKE_CURRENT_SOURCE_DIR}/include")
    target_link_libraries(tdlua_p21_lua_close_sentinel PRIVATE
        tdlua ${LUA_LIBRARIES})
    target_compile_features(tdlua_p21_lua_close_sentinel PRIVATE cxx_std_11)
    target_compile_definitions(tdlua_p21_lua_close_sentinel PRIVATE TDLUA_TESTING)
    if(TDLUA_USE_LUA51_CONTINUATION)
        target_compile_definitions(tdlua_p21_lua_close_sentinel PRIVATE
            TDLUA_USE_LUA51_CONTINUATION)
    endif()
    if(TDLUA_USE_LUAJIT_CONTINUATION)
        target_compile_definitions(tdlua_p21_lua_close_sentinel PRIVATE
            TDLUA_USE_LUAJIT_CONTINUATION)
    endif()
    tdlua_enable_sanitizers(tdlua_p21_lua_close_sentinel)
    add_test(NAME tdlua_p21_lua_close_sentinel
        COMMAND tdlua_p21_lua_close_sentinel)
    tdlua_enable_sanitizer_test_runtime(tdlua_p21_lua_close_sentinel)

    set(_tdlua_p21_probes
        cancel_settle_oom_probe
        completion_error_flag_probe
        completion_error_oom_probe
        completion_readiness_probe
        enqueue_oom_probe
        handle_anchor_probe
        metatable_leak_probe
        metatable_oom_probe
        metatable_repair_probe
        multi_vm_probe
        oom_probe
        ownership_probe
        partial_meta_probe
        promote_oom_probe
        registry_lifetime_probe
        registry_lifetime_probe2
        second_longjmp_probe
        token_lifetime_probe
    )
    if(WIN32)
        # The original probe replaces global operator new, which is a suspect
        # fault-injection method on the MSVC runtime and currently crashes.
        # The hook probe covers the same R12 property without replacing
        # operator new, so the R12 regression stays enabled on Windows with one
        # test, not zero. Both probes run on Linux and macOS.
        list(REMOVE_ITEM _tdlua_p21_probes second_longjmp_probe)
    endif()
    list(APPEND _tdlua_p21_probes second_longjmp_hook_probe)
    # R12-B: deterministic fault injection for the token publication.
    # The hook is compiled only under TDLUA_TESTING and is never installed
    # in a production build.
    list(APPEND _tdlua_p21_probes completion_token_phase_probe)
    foreach(_tdlua_p21_probe IN LISTS _tdlua_p21_probes)
        add_executable(tdlua_p21_${_tdlua_p21_probe}
            "tests/p21/${_tdlua_p21_probe}.cpp")
        target_include_directories(tdlua_p21_${_tdlua_p21_probe} PRIVATE
            ${LUA_INCLUDE_DIRS} "${CMAKE_CURRENT_SOURCE_DIR}/include")
        target_link_libraries(tdlua_p21_${_tdlua_p21_probe} PRIVATE
            ${LUA_LIBRARIES})
        target_compile_features(tdlua_p21_${_tdlua_p21_probe} PRIVATE
            cxx_std_14)
        target_compile_definitions(tdlua_p21_${_tdlua_p21_probe} PRIVATE
            TDLUA_TESTING)
        if(TDLUA_USE_LUA51_CONTINUATION)
            target_compile_definitions(tdlua_p21_${_tdlua_p21_probe}
                PRIVATE TDLUA_USE_LUA51_CONTINUATION)
        endif()
        if(TDLUA_USE_LUAJIT_CONTINUATION)
            target_compile_definitions(tdlua_p21_${_tdlua_p21_probe}
                PRIVATE TDLUA_USE_LUAJIT_CONTINUATION)
        endif()
        tdlua_enable_sanitizers(tdlua_p21_${_tdlua_p21_probe})
        add_test(NAME tdlua_p21_${_tdlua_p21_probe}
            COMMAND tdlua_p21_${_tdlua_p21_probe})
    endforeach()

    if(_tdlua_backend STREQUAL "json" AND NOT TDLUA_USE_LUA51_CONTINUATION)
        add_executable(tdlua_fake_client_test "tests/fake_client_test.cpp")
        target_include_directories(tdlua_fake_client_test PRIVATE
            ${LUA_INCLUDE_DIRS} "${CMAKE_CURRENT_SOURCE_DIR}/include"
            "${CMAKE_CURRENT_SOURCE_DIR}/src")
        target_compile_definitions(tdlua_fake_client_test PRIVATE TDLUA_TESTING)
        target_compile_features(tdlua_fake_client_test PRIVATE cxx_std_11)
        target_link_libraries(tdlua_fake_client_test PRIVATE tdlua ${LUA_LIBRARIES})
        tdlua_enable_sanitizers(tdlua_fake_client_test)
        add_test(NAME tdlua_fake_client COMMAND tdlua_fake_client_test)
        add_test(NAME tdlua_handler_retention_paths
                 COMMAND tdlua_fake_client_test --handler-retention-paths)
        add_test(NAME tdlua_handler_retention_retained
                 COMMAND tdlua_fake_client_test --handler-retention-retained)
        add_test(NAME tdlua_handler_retention_metrics
                 COMMAND tdlua_fake_client_test --handler-retention-metrics)
        add_test(NAME tdlua_terminal_shutdown
                 COMMAND tdlua_fake_client_test --terminal-close-only)
        add_test(NAME tdlua_harness_cleanup COMMAND tdlua_fake_client_test --harness-failure-only)
        add_test(NAME tdlua_hardening_fake
            COMMAND tdlua_fake_client_test --hardening-only)
        add_test(NAME tdlua_handler_only_prefilter
            COMMAND tdlua_fake_client_test --handler-only-prefilter)
        add_test(NAME tdlua_handler_mutation
            COMMAND tdlua_fake_client_test --handler-mutation-only)
        add_test(NAME tdlua_managed_driver
            COMMAND tdlua_fake_client_test --m4-only
        )
        add_test(NAME tdlua_m5_conformance
            COMMAND tdlua_fake_client_test --m5-only
        )

        if(_tdlua_backend STREQUAL "json")
        add_executable(tdlua_composition_fake_test
            "tests/composition_fake_test.cpp")
        target_include_directories(tdlua_composition_fake_test PRIVATE
            ${LUA_INCLUDE_DIRS} "${CMAKE_CURRENT_SOURCE_DIR}/include"
            "${CMAKE_CURRENT_SOURCE_DIR}/src")
        target_compile_definitions(tdlua_composition_fake_test PRIVATE
            TDLUA_TESTING)
        if(TDLUA_FAST_PATH_DISABLED)
          target_compile_definitions(tdlua_composition_fake_test PRIVATE
              TDLUA_DISABLE_SYNC_FAST_PATH)
        endif()
        target_compile_features(tdlua_composition_fake_test PRIVATE cxx_std_11)
        target_link_libraries(tdlua_composition_fake_test PRIVATE
            tdlua ${LUA_LIBRARIES})
        tdlua_enable_sanitizers(tdlua_composition_fake_test)
        add_test(NAME tdlua_composition_fake
            COMMAND tdlua_composition_fake_test)
        set_tests_properties(tdlua_composition_fake PROPERTIES
            SKIP_RETURN_CODE 77)
        endif()

        add_executable(tdlua_composition_routing_fake_test
            "tests/composition_routing_fake_test.cpp")
        target_include_directories(tdlua_composition_routing_fake_test PRIVATE
            ${LUA_INCLUDE_DIRS} "${CMAKE_CURRENT_SOURCE_DIR}/include"
            "${CMAKE_CURRENT_SOURCE_DIR}/src")
        target_compile_definitions(tdlua_composition_routing_fake_test PRIVATE
            TDLUA_TESTING)
        if(TDLUA_FAST_PATH_DISABLED OR TDLUA_DISABLE_SYNC_FAST_PATH)
          target_compile_definitions(tdlua_composition_routing_fake_test PRIVATE
              TDLUA_DISABLE_SYNC_FAST_PATH)
        endif()
        target_compile_features(tdlua_composition_routing_fake_test PRIVATE
            cxx_std_11)
        target_link_libraries(tdlua_composition_routing_fake_test PRIVATE
            tdlua ${LUA_LIBRARIES})
        tdlua_enable_sanitizers(tdlua_composition_routing_fake_test)
        add_test(NAME tdlua_composition_routing_fake_sync
            COMMAND tdlua_composition_routing_fake_test sync)
        set_tests_properties(tdlua_composition_routing_fake_sync PROPERTIES
            SKIP_RETURN_CODE 77)
        add_test(NAME tdlua_composition_routing_fake_async
            COMMAND tdlua_composition_routing_fake_test async)

        add_executable(tdlua_sync_execute_fake_test
            "tests/sync_execute_fake_test.cpp")
        target_include_directories(tdlua_sync_execute_fake_test PRIVATE
            ${LUA_INCLUDE_DIRS} "${CMAKE_CURRENT_SOURCE_DIR}/include"
            "${CMAKE_CURRENT_SOURCE_DIR}/src")
        target_compile_definitions(tdlua_sync_execute_fake_test PRIVATE
            TDLUA_TESTING)
        target_compile_features(tdlua_sync_execute_fake_test PRIVATE cxx_std_11)
        target_link_libraries(tdlua_sync_execute_fake_test PRIVATE
            tdlua ${LUA_LIBRARIES})
        tdlua_enable_sanitizers(tdlua_sync_execute_fake_test)
        add_test(NAME tdlua_sync_execute_fake
            COMMAND tdlua_sync_execute_fake_test)
        # 77 means the build disabled the managed fast path because the
        # classifier could not be verified for the linked TDLib.
        set_tests_properties(tdlua_sync_execute_fake PROPERTIES
            SKIP_RETURN_CODE 77)
        if(TDLUA_FAST_PATH_DISABLED OR TDLUA_DISABLE_SYNC_FAST_PATH)
          target_compile_definitions(tdlua_sync_execute_fake_test PRIVATE
              TDLUA_DISABLE_SYNC_FAST_PATH)
        endif()

        add_executable(tdlua_simple_bot_example_test
            "tests/simple_bot_example_test.cpp"
        )
        target_include_directories(tdlua_simple_bot_example_test PRIVATE
            ${LUA_INCLUDE_DIRS} "${CMAKE_CURRENT_SOURCE_DIR}/include"
            "${CMAKE_CURRENT_SOURCE_DIR}/src")
        target_compile_definitions(tdlua_simple_bot_example_test PRIVATE
            TDLUA_TESTING
            TDLUA_SIMPLE_BOT_SOURCE_DIR="${CMAKE_CURRENT_SOURCE_DIR}")
        target_compile_features(tdlua_simple_bot_example_test PRIVATE cxx_std_11)
        target_link_libraries(tdlua_simple_bot_example_test PRIVATE
            tdlua ${LUA_LIBRARIES})
        tdlua_enable_sanitizers(tdlua_simple_bot_example_test)
        add_test(NAME tdlua_simple_bot_example
            COMMAND tdlua_simple_bot_example_test
        )

        add_executable(tdlua_async_demo_test
            "tests/async_demo_test.cpp"
        )
        target_include_directories(tdlua_async_demo_test PRIVATE
            ${LUA_INCLUDE_DIRS} "${CMAKE_CURRENT_SOURCE_DIR}/include"
            "${CMAKE_CURRENT_SOURCE_DIR}/src")
        target_compile_definitions(tdlua_async_demo_test PRIVATE
            TDLUA_TESTING
            TDLUA_ASYNC_DEMO_SOURCE_DIR="${CMAKE_CURRENT_SOURCE_DIR}")
        target_compile_features(tdlua_async_demo_test PRIVATE cxx_std_11)
        target_link_libraries(tdlua_async_demo_test PRIVATE
            tdlua ${LUA_LIBRARIES})
        tdlua_enable_sanitizers(tdlua_async_demo_test)
        add_test(NAME tdlua_async_demo
            COMMAND tdlua_async_demo_test
        )
    endif()

    if(TDLUA_USE_LUA51_CONTINUATION)
        add_executable(tdlua_lua51_wait_fault_test "tests/lua51_wait_fault_test.cpp")
        target_include_directories(tdlua_lua51_wait_fault_test PRIVATE
            ${LUA_INCLUDE_DIRS} "${CMAKE_CURRENT_SOURCE_DIR}/include")
        target_link_libraries(tdlua_lua51_wait_fault_test PRIVATE ${LUA_LIBRARIES})
        target_compile_features(tdlua_lua51_wait_fault_test PRIVATE cxx_std_11)
        target_compile_definitions(tdlua_lua51_wait_fault_test PRIVATE TDLUA_TESTING)
        tdlua_enable_sanitizers(tdlua_lua51_wait_fault_test)
        add_test(NAME tdlua_lua51_wait_fault COMMAND tdlua_lua51_wait_fault_test)
        add_executable(tdlua_lua51_managed_test "tests/lua51_managed_test.cpp")
        target_include_directories(tdlua_lua51_managed_test PRIVATE
            ${LUA_INCLUDE_DIRS} "${CMAKE_CURRENT_SOURCE_DIR}/include"
            "${CMAKE_CURRENT_SOURCE_DIR}/src")
        target_compile_definitions(tdlua_lua51_managed_test PRIVATE TDLUA_TESTING
            TDLUA_LUA51_SCRIPT="${CMAKE_CURRENT_SOURCE_DIR}/tests/lua51_managed.lua")
        target_compile_features(tdlua_lua51_managed_test PRIVATE cxx_std_11)
        target_link_libraries(tdlua_lua51_managed_test PRIVATE tdlua ${LUA_LIBRARIES})
        if(_tdlua_backend STREQUAL "native")
            target_compile_definitions(tdlua_lua51_managed_test PRIVATE TDLUA_NATIVE_BACKEND)
            target_include_directories(tdlua_lua51_managed_test PRIVATE
                "${CMAKE_CURRENT_SOURCE_DIR}/td"
                "${_tdlua_native_td_include_dirs}")
            target_compile_features(tdlua_lua51_managed_test PRIVATE cxx_std_23)
            tdlua_link_native_test_tdlib(tdlua_lua51_managed_test)
        endif()
        tdlua_enable_sanitizers(tdlua_lua51_managed_test)
        add_test(NAME tdlua_lua51_managed COMMAND tdlua_lua51_managed_test)
        set_tests_properties(tdlua_lua51_managed PROPERTIES TIMEOUT 30)
    endif()

    find_package(Threads REQUIRED)
    add_executable(tdlua_vm_threads_test "tests/vm_threads_test.cpp")
    target_include_directories(tdlua_vm_threads_test PRIVATE ${LUA_INCLUDE_DIRS}
        "${CMAKE_CURRENT_SOURCE_DIR}/include")
    target_link_libraries(tdlua_vm_threads_test PRIVATE ${LUA_LIBRARIES}
        tdlua_lua_runtime Threads::Threads)
    target_compile_features(tdlua_vm_threads_test PRIVATE cxx_std_11)
    tdlua_enable_sanitizers(tdlua_vm_threads_test)
    add_test(NAME tdlua_vm_threads COMMAND tdlua_vm_threads_test)
    set_tests_properties(tdlua_vm_threads PROPERTIES TIMEOUT 30)

    add_executable(tdlua_release_test "tests/release_test.cpp")
    target_include_directories(tdlua_release_test PRIVATE ${LUA_INCLUDE_DIRS}
        "${CMAKE_CURRENT_SOURCE_DIR}/include" "${CMAKE_CURRENT_SOURCE_DIR}/src")
    target_link_libraries(tdlua_release_test PRIVATE tdlua ${LUA_LIBRARIES} tdlua_lua_runtime)
    target_compile_definitions(tdlua_release_test PRIVATE TDLUA_TESTING)
    target_compile_features(tdlua_release_test PRIVATE cxx_std_11)
    if(_tdlua_backend STREQUAL "native")
        target_compile_definitions(tdlua_release_test PRIVATE TDLUA_NATIVE_BACKEND)
        target_include_directories(tdlua_release_test PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/td"
            "${_tdlua_native_td_include_dirs}")
        target_compile_features(tdlua_release_test PRIVATE cxx_std_23)
        tdlua_link_native_test_tdlib(tdlua_release_test)
    endif()
    tdlua_enable_sanitizers(tdlua_release_test)
    add_test(NAME tdlua_release COMMAND tdlua_release_test)
    set_tests_properties(tdlua_release PROPERTIES TIMEOUT 30)
    if(NOT TDLUA_USE_LUA51_CONTINUATION)
        add_executable(tdlua_uploadtravis_test "tests/uploadtravis_test.cpp")
        target_include_directories(tdlua_uploadtravis_test PRIVATE ${LUA_INCLUDE_DIRS}
            "${CMAKE_CURRENT_SOURCE_DIR}/include" "${CMAKE_CURRENT_SOURCE_DIR}/src")
        target_link_libraries(tdlua_uploadtravis_test PRIVATE tdlua ${LUA_LIBRARIES}
            tdlua_lua_runtime)
        target_compile_definitions(tdlua_uploadtravis_test PRIVATE TDLUA_TESTING)
        target_compile_features(tdlua_uploadtravis_test PRIVATE cxx_std_11)
        if(_tdlua_backend STREQUAL "native")
            target_compile_definitions(tdlua_uploadtravis_test PRIVATE TDLUA_NATIVE_BACKEND)
            target_include_directories(tdlua_uploadtravis_test PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/td"
                "${_tdlua_native_td_include_dirs}")
            target_compile_features(tdlua_uploadtravis_test PRIVATE cxx_std_23)
            tdlua_link_native_test_tdlib(tdlua_uploadtravis_test)
        endif()
        tdlua_enable_sanitizers(tdlua_uploadtravis_test)
        add_test(NAME tdlua_uploadtravis COMMAND tdlua_uploadtravis_test
            "${CMAKE_CURRENT_SOURCE_DIR}/examples/uploadtravis.lua")
        set_tests_properties(tdlua_uploadtravis PROPERTIES TIMEOUT 30)
    endif()
    if(TDLUA_USE_LUAJIT_CONTINUATION)
        add_test(NAME tdlua_release_jit_off COMMAND tdlua_release_test --jit-off)
        add_test(NAME tdlua_vm_threads_jit_off COMMAND tdlua_vm_threads_test --jit-off)
        set_tests_properties(tdlua_release_jit_off tdlua_vm_threads_jit_off PROPERTIES TIMEOUT 30)
    endif()

    if(_tdlua_backend STREQUAL "native")
        add_executable(tdlua_native_codec_test
            "tests/native_codec_test.cpp"
        )
        target_include_directories(tdlua_native_codec_test PRIVATE
            ${LUA_INCLUDE_DIRS}
            "${CMAKE_CURRENT_SOURCE_DIR}/include"
            "${CMAKE_CURRENT_SOURCE_DIR}/td"
            "${_tdlua_native_td_include_dirs}"
            "${TDLUA_NATIVE_GENERATED_DIR}"
        )
        if(NOT TDLUA_BUNDLED_TDLIB)
            target_include_directories(tdlua_native_codec_test PRIVATE
                "${CMAKE_CURRENT_SOURCE_DIR}/td/tdutils"
                "${_tdlua_codegen_build_dir}/td/tdutils")
        endif()
        target_link_libraries(tdlua_native_codec_test PRIVATE tdlua ${LUA_LIBRARIES})
        target_link_libraries(tdlua_native_codec_test PRIVATE
            ${_tdlua_tdjson_private_target})
        target_compile_features(tdlua_native_codec_test PRIVATE cxx_std_23)
        tdlua_enable_sanitizers(tdlua_native_codec_test)
        if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
            target_compile_options(tdlua_native_codec_test PRIVATE -fno-sanitize=vptr)
        endif()
        add_dependencies(tdlua_native_codec_test tdlua_native_generated)
        add_test(NAME tdlua_native_codec COMMAND tdlua_native_codec_test)

        add_executable(tdlua_native_decoder_safety_test
            "tests/native_decoder_safety_test.cpp"
        )
        target_include_directories(tdlua_native_decoder_safety_test PRIVATE
            ${LUA_INCLUDE_DIRS}
            "${CMAKE_CURRENT_SOURCE_DIR}/include"
            "${CMAKE_CURRENT_SOURCE_DIR}/td"
            "${_tdlua_native_td_include_dirs}"
            "${TDLUA_NATIVE_GENERATED_DIR}"
        )
        target_link_libraries(tdlua_native_decoder_safety_test PRIVATE
            tdlua ${LUA_LIBRARIES})
        target_compile_features(tdlua_native_decoder_safety_test PRIVATE cxx_std_23)
        tdlua_enable_sanitizers(tdlua_native_decoder_safety_test)
        if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
            target_compile_options(tdlua_native_decoder_safety_test PRIVATE
                -fno-sanitize=vptr)
        endif()
        add_dependencies(tdlua_native_decoder_safety_test tdlua_native_generated)
        add_test(NAME tdlua_native_decoder_safety
                 COMMAND tdlua_native_decoder_safety_test)

        add_executable(tdlua_native_generic_ticket_test
            "tests/native_generic_ticket_test.cpp")
        target_include_directories(tdlua_native_generic_ticket_test PRIVATE
            ${LUA_INCLUDE_DIRS}
            "${CMAKE_CURRENT_SOURCE_DIR}/include"
            "${CMAKE_CURRENT_SOURCE_DIR}/td"
            "${_tdlua_native_td_include_dirs}"
            "${TDLUA_NATIVE_GENERATED_DIR}")
        if(NOT TDLUA_BUNDLED_TDLIB)
            target_include_directories(tdlua_native_generic_ticket_test PRIVATE
                "${CMAKE_CURRENT_SOURCE_DIR}/td/tdutils"
                "${_tdlua_codegen_build_dir}/td/tdutils")
        endif()
        target_link_libraries(tdlua_native_generic_ticket_test PRIVATE
            tdlua ${LUA_LIBRARIES} tdlua_lua_runtime
            ${_tdlua_tdjson_private_target})
        target_compile_features(tdlua_native_generic_ticket_test PRIVATE cxx_std_23)
        target_compile_definitions(tdlua_native_generic_ticket_test PRIVATE
            TDLUA_TESTING TDLUA_NATIVE_BACKEND)
        tdlua_enable_sanitizers(tdlua_native_generic_ticket_test)
        if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
            target_compile_options(tdlua_native_generic_ticket_test PRIVATE
                -fno-sanitize=vptr)
        endif()
        add_dependencies(tdlua_native_generic_ticket_test tdlua_native_generated)
        add_test(NAME tdlua_native_generic_ticket
            COMMAND tdlua_native_generic_ticket_test)

        add_executable(tdlua_native_schema_test
            "tests/native_schema_test.cpp"
        )
        target_link_libraries(tdlua_native_schema_test PRIVATE
            ${_tdlua_native_codegen_library_target})
        target_compile_features(tdlua_native_schema_test PRIVATE cxx_std_23)
        tdlua_enable_sanitizers(tdlua_native_schema_test)
        if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
            target_compile_options(tdlua_native_schema_test PRIVATE -fno-sanitize=vptr)
        endif()
        add_dependencies(tdlua_native_schema_test tdlua_native_generated)
        add_test(NAME tdlua_native_schema
            COMMAND tdlua_native_schema_test
                    "${TDLUA_TD_API_TLO}"
                    "${TDLUA_NATIVE_GENERATED_DIR}"
                    "${TDLUA_NATIVE_SHARD_COUNT}")
    endif()

    add_executable(tdlua_model_benchmark "tests/model_benchmark.cpp")
    target_include_directories(tdlua_model_benchmark PRIVATE
        ${LUA_INCLUDE_DIRS}
        "${CMAKE_CURRENT_SOURCE_DIR}/include"
    )
    target_link_libraries(tdlua_model_benchmark PRIVATE ${LUA_LIBRARIES})
    tdlua_enable_sanitizers(tdlua_model_benchmark)
    set_property(TARGET tdlua_model_benchmark PROPERTY CXX_STANDARD 11)

    # TDLUA_LUA_EXECUTABLE is an explicit test-harness override. Preserve it
    # when FindLua also reports an interpreter from a different runtime.
    if(NOT TDLUA_LUA_EXECUTABLE AND LUA_EXECUTABLE)
        set(TDLUA_LUA_EXECUTABLE "${LUA_EXECUTABLE}")
    elseif(NOT TDLUA_LUA_EXECUTABLE)
        find_program(TDLUA_LUA_EXECUTABLE
            NAMES "lua${TDLUA_LUA_VERSION}" lua5.5 lua5.4 lua5.3 lua5.2 lua5.1 luajit lua)
    endif()
    if(TDLUA_LUA_EXECUTABLE AND TDLUA_USE_LUA51_CONTINUATION)
        add_test(NAME tdlua_lua51_backend
            COMMAND ${TDLUA_LUA_EXECUTABLE} "${CMAKE_CURRENT_SOURCE_DIR}/tests/lua51_backend.lua"
                "$<TARGET_FILE_DIR:tdlua>")
        set_tests_properties(tdlua_lua51_backend PROPERTIES TIMEOUT 30)
        tdlua_enable_sanitizer_test_runtime(tdlua_lua51_backend)
        add_test(NAME tdlua_lua51_sync_execute
            COMMAND ${TDLUA_LUA_EXECUTABLE}
                "${CMAKE_CURRENT_SOURCE_DIR}/tests/sync_execute_lua51.lua"
                "$<TARGET_FILE_DIR:tdlua>")
        set_tests_properties(tdlua_lua51_sync_execute PROPERTIES TIMEOUT 60)
        tdlua_enable_sanitizer_test_runtime(tdlua_lua51_sync_execute)
    elseif(TDLUA_LUA_EXECUTABLE)
        if(TDLUA_USE_LUAJIT_CONTINUATION)
            foreach(mode on off)
                add_test(NAME tdlua_luajit_${mode}
                    COMMAND ${TDLUA_LUA_EXECUTABLE} "${CMAKE_CURRENT_SOURCE_DIR}/tests/luajit.lua"
                        "$<TARGET_FILE_DIR:tdlua>" ${mode})
                set_tests_properties(tdlua_luajit_${mode} PROPERTIES TIMEOUT 30)
                tdlua_enable_sanitizer_test_runtime(tdlua_luajit_${mode})
            endforeach()
        endif()
        add_test(NAME tdlua_hardening_backend
            COMMAND ${TDLUA_LUA_EXECUTABLE}
                    "${CMAKE_CURRENT_SOURCE_DIR}/tests/hardening.lua"
                    "$<TARGET_FILE_DIR:tdlua>")
        set_tests_properties(tdlua_hardening_backend PROPERTIES TIMEOUT 30)
        tdlua_enable_sanitizer_test_runtime(tdlua_hardening_backend)
        add_test(NAME tdlua_lifecycle
            COMMAND ${TDLUA_LUA_EXECUTABLE}
                    "${CMAKE_CURRENT_SOURCE_DIR}/tests/lifecycle.lua"
                    "$<TARGET_FILE_DIR:tdlua>"
        )
        add_test(NAME tdlua_async
            COMMAND ${TDLUA_LUA_EXECUTABLE}
                    "${CMAKE_CURRENT_SOURCE_DIR}/tests/async.lua"
                    "$<TARGET_FILE_DIR:tdlua>"
        )
        if(TDLUA_FAST_PATH_DISABLED)
          set(_tdlua_fast_path_state "disabled")
        else()
          set(_tdlua_fast_path_state "enabled")
        endif()
        add_test(NAME tdlua_sync_execute_fast_path
            COMMAND ${TDLUA_LUA_EXECUTABLE}
                    "${CMAKE_CURRENT_SOURCE_DIR}/tests/sync_execute_fast_path.lua"
                    "$<TARGET_FILE_DIR:tdlua>"
                    "${_tdlua_fast_path_state}"
        )
        set_tests_properties(tdlua_sync_execute_fast_path PROPERTIES
            TIMEOUT 60 SKIP_RETURN_CODE 77)
        if(_tdlua_backend STREQUAL "native")
            add_executable(tdlua_composition_routing_native_fake_test
                "tests/composition_routing_native_fake_test.cpp")
            target_include_directories(
                tdlua_composition_routing_native_fake_test PRIVATE
                ${LUA_INCLUDE_DIRS} "${CMAKE_CURRENT_SOURCE_DIR}/include"
                "${CMAKE_CURRENT_SOURCE_DIR}/src"
                "${TDLUA_NATIVE_GENERATED_DIR}"
                "${_tdlua_native_td_include_dirs}"
                "${CMAKE_CURRENT_SOURCE_DIR}/td")
            target_compile_definitions(
                tdlua_composition_routing_native_fake_test PRIVATE
                TDLUA_TESTING TDLUA_TEST_BACKEND_NATIVE)
            if(TDLUA_FAST_PATH_DISABLED OR TDLUA_DISABLE_SYNC_FAST_PATH)
              target_compile_definitions(
                  tdlua_composition_routing_native_fake_test PRIVATE
                  TDLUA_DISABLE_SYNC_FAST_PATH)
            endif()
            target_compile_features(
                tdlua_composition_routing_native_fake_test PRIVATE cxx_std_11)
            # The suite constructs td_api objects, so it needs TDLib's own
            # headers and symbols, not only what tdlua links privately.
            target_link_libraries(
                tdlua_composition_routing_native_fake_test PRIVATE
                tdlua Td::TdStatic ${LUA_LIBRARIES})
            tdlua_enable_sanitizers(tdlua_composition_routing_native_fake_test)
            add_test(NAME tdlua_composition_routing_native_fake_sync
                COMMAND tdlua_composition_routing_native_fake_test sync)
            set_tests_properties(
                tdlua_composition_routing_native_fake_sync PROPERTIES
                SKIP_RETURN_CODE 77)
            add_test(NAME tdlua_composition_routing_native_fake_async
                COMMAND tdlua_composition_routing_native_fake_test async)

            add_executable(tdlua_composition_native_fake_test
                "tests/composition_native_fake_test.cpp")
            target_include_directories(tdlua_composition_native_fake_test PRIVATE
                ${LUA_INCLUDE_DIRS}
                "${CMAKE_CURRENT_SOURCE_DIR}/include"
                "${CMAKE_CURRENT_SOURCE_DIR}/td"
                "${_tdlua_native_td_include_dirs}"
                "${TDLUA_NATIVE_GENERATED_DIR}")
            if(NOT TDLUA_BUNDLED_TDLIB)
                target_include_directories(tdlua_composition_native_fake_test PRIVATE
                    "${CMAKE_CURRENT_SOURCE_DIR}/td/tdutils"
                    "${_tdlua_codegen_build_dir}/td/tdutils")
            endif()
            target_link_libraries(tdlua_composition_native_fake_test PRIVATE
                tdlua ${LUA_LIBRARIES} ${_tdlua_tdjson_private_target})
            target_compile_features(tdlua_composition_native_fake_test PRIVATE
                cxx_std_23)
            target_compile_definitions(tdlua_composition_native_fake_test PRIVATE
                TDLUA_TESTING TDLUA_NATIVE_BACKEND)
            tdlua_enable_sanitizers(tdlua_composition_native_fake_test)
            if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
                target_compile_options(tdlua_composition_native_fake_test PRIVATE
                    -fno-sanitize=vptr)
            endif()
            add_dependencies(tdlua_composition_native_fake_test
                tdlua_native_generated)
            add_test(NAME tdlua_composition_native_fake
                COMMAND tdlua_composition_native_fake_test)
            set_tests_properties(tdlua_composition_native_fake PROPERTIES TIMEOUT 60)
            tdlua_enable_sanitizer_test_runtime(tdlua_composition_native_fake)

            # Operator-new interposition reaches a shared tdlua on ELF and
            # Mach-O, so the binding-level allocation-failure test runs on
            # UNIX only. Windows still compiles the same binding code and runs
            # the full native suite.
            if(UNIX)
                add_executable(tdlua_handler_binding_atomicity_test
                    "tests/handler_binding_atomicity_test.cpp")
                target_include_directories(
                    tdlua_handler_binding_atomicity_test PRIVATE
                    ${LUA_INCLUDE_DIRS}
                    "${CMAKE_CURRENT_SOURCE_DIR}/include"
                    "${CMAKE_CURRENT_SOURCE_DIR}/td"
                    "${_tdlua_native_td_include_dirs}"
                    "${TDLUA_NATIVE_GENERATED_DIR}")
                if(NOT TDLUA_BUNDLED_TDLIB)
                    target_include_directories(
                        tdlua_handler_binding_atomicity_test PRIVATE
                        "${CMAKE_CURRENT_SOURCE_DIR}/td/tdutils"
                        "${_tdlua_codegen_build_dir}/td/tdutils")
                endif()
                target_link_libraries(tdlua_handler_binding_atomicity_test PRIVATE
                    tdlua ${LUA_LIBRARIES} ${_tdlua_tdjson_private_target})
                target_compile_features(tdlua_handler_binding_atomicity_test
                    PRIVATE cxx_std_23)
                target_compile_definitions(
                    tdlua_handler_binding_atomicity_test PRIVATE
                    TDLUA_TESTING TDLUA_NATIVE_BACKEND)
                tdlua_enable_sanitizers(tdlua_handler_binding_atomicity_test)
                if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
                    target_compile_options(
                        tdlua_handler_binding_atomicity_test PRIVATE
                        -fno-sanitize=vptr)
                endif()
                add_dependencies(tdlua_handler_binding_atomicity_test
                    tdlua_native_generated)
                add_test(NAME tdlua_handler_binding_atomicity
                    COMMAND tdlua_handler_binding_atomicity_test)
                set_tests_properties(tdlua_handler_binding_atomicity PROPERTIES
                    TIMEOUT 120)
                tdlua_enable_sanitizer_test_runtime(
                    tdlua_handler_binding_atomicity)
            endif()
        endif()
        add_test(NAME tdlua_composition_sync_path
            COMMAND ${TDLUA_LUA_EXECUTABLE}
                    "${CMAKE_CURRENT_SOURCE_DIR}/tests/composition_sync_path.lua"
                    "$<TARGET_FILE_DIR:tdlua>"
                    "${_tdlua_fast_path_state}"
        )
        set_tests_properties(tdlua_composition_sync_path PROPERTIES
            TIMEOUT 60 SKIP_RETURN_CODE 77)
        tdlua_enable_sanitizer_test_runtime(tdlua_composition_sync_path)
        if(_tdlua_backend STREQUAL "native")
            add_test(NAME tdlua_sync_execute_native_metamethod
                COMMAND ${TDLUA_LUA_EXECUTABLE}
                        "${CMAKE_CURRENT_SOURCE_DIR}/tests/sync_execute_native_metamethod.lua"
                        "$<TARGET_FILE_DIR:tdlua>"
            )
            set_tests_properties(tdlua_sync_execute_native_metamethod
                PROPERTIES TIMEOUT 30)
            tdlua_enable_sanitizer_test_runtime(
                tdlua_sync_execute_native_metamethod)
        endif()
        add_test(NAME tdlua_backend_parity
            COMMAND ${TDLUA_LUA_EXECUTABLE}
                    "${CMAKE_CURRENT_SOURCE_DIR}/tests/backend_parity.lua"
                    "$<TARGET_FILE_DIR:tdlua>"
        )
        add_test(NAME tdlua_e2e_smoke
            COMMAND ${TDLUA_LUA_EXECUTABLE}
                    "${CMAKE_CURRENT_SOURCE_DIR}/tests/e2e_smoke.lua"
                    "$<TARGET_FILE_DIR:tdlua>"
        )
        add_test(NAME tdlua_managed_driver_backend
            COMMAND ${TDLUA_LUA_EXECUTABLE}
                    "${CMAKE_CURRENT_SOURCE_DIR}/tests/managed_driver.lua"
                    "$<TARGET_FILE_DIR:tdlua>"
        )
        set_tests_properties(tdlua_managed_driver_backend PROPERTIES TIMEOUT 30)
        if(APPLE)
            add_executable(tdlua_macos_residency_test
                "tests/macos_module_residency_test.cpp")
            if(_tdlua_backend STREQUAL "native")
                target_compile_definitions(tdlua_macos_residency_test PRIVATE
                    TDLUA_NATIVE_BACKEND)
            endif()
            target_include_directories(tdlua_macos_residency_test PRIVATE
                ${LUA_INCLUDE_DIRS})
            target_link_libraries(tdlua_macos_residency_test PRIVATE
                ${LUA_LIBRARIES} ${CMAKE_DL_LIBS})
            target_compile_features(tdlua_macos_residency_test PRIVATE cxx_std_11)
            add_dependencies(tdlua_macos_residency_test tdlua)
            add_test(NAME tdlua_macos_residency
                COMMAND tdlua_macos_residency_test "$<TARGET_FILE:tdlua>")
            set_tests_properties(tdlua_macos_residency PROPERTIES TIMEOUT 30)
        elseif(WIN32)
            add_executable(tdlua_windows_residency_test
                "tests/windows_module_residency_test.cpp")
            if(_tdlua_backend STREQUAL "native")
                target_compile_definitions(tdlua_windows_residency_test PRIVATE
                    TDLUA_NATIVE_BACKEND)
            endif()
            target_include_directories(tdlua_windows_residency_test PRIVATE
                ${LUA_INCLUDE_DIRS})
            target_link_libraries(tdlua_windows_residency_test PRIVATE
                ${LUA_LIBRARIES})
            target_compile_features(tdlua_windows_residency_test PRIVATE cxx_std_11)
            add_dependencies(tdlua_windows_residency_test tdlua)
            add_test(NAME tdlua_windows_residency
                COMMAND tdlua_windows_residency_test "$<TARGET_FILE_DIR:tdlua>")
            set_tests_properties(tdlua_windows_residency PROPERTIES TIMEOUT 120)
        endif()
        tdlua_enable_sanitizer_test_runtime(
            tdlua_lifecycle
            tdlua_async
            tdlua_sync_execute_fast_path
            tdlua_composition_sync_path
            tdlua_backend_parity
            tdlua_e2e_smoke
            tdlua_managed_driver_backend
        )
    endif()

    if(TDLUA_LUA_EXECUTABLE)
        foreach(_tdlua_p21_lua_probe IN ITEMS
                completion_semantics
                liveness_probe
                error_delivery_probe
                dual_error_probe
                lua_close_pending)
            add_test(NAME tdlua_p21_${_tdlua_p21_lua_probe}
                COMMAND ${TDLUA_LUA_EXECUTABLE}
                        "${CMAKE_CURRENT_SOURCE_DIR}/tests/p21/${_tdlua_p21_lua_probe}.lua"
                        "$<TARGET_FILE_DIR:tdlua>"
                        "${CMAKE_CURRENT_SOURCE_DIR}")
            set_tests_properties(tdlua_p21_${_tdlua_p21_lua_probe}
                PROPERTIES TIMEOUT 60)
            tdlua_enable_sanitizer_test_runtime(
                tdlua_p21_${_tdlua_p21_lua_probe})
        endforeach()
    endif()
    if(CMAKE_SYSTEM_NAME STREQUAL "Linux" AND TDLUA_LUA_EXECUTABLE)
        if(TDLUA_MEDIA)
            set(_tdlua_media_test_profile enabled)
        else()
            set(_tdlua_media_test_profile disabled)
        endif()
        add_test(NAME tdlua_media_foundations COMMAND ${TDLUA_LUA_EXECUTABLE}
            "${CMAKE_CURRENT_SOURCE_DIR}/tests/media_foundations.lua"
            "$<TARGET_FILE_DIR:tdlua>" "${_tdlua_media_test_profile}")
        set_tests_properties(tdlua_media_foundations PROPERTIES TIMEOUT 30)
        tdlua_enable_sanitizer_test_runtime(tdlua_media_foundations)
        if(TDLUA_MEDIA)
            add_test(NAME tdlua_rtc_offline COMMAND "${TDLUA_LUA_EXECUTABLE}"
                "${CMAKE_CURRENT_SOURCE_DIR}/tests/rtc_offline.lua" "$<TARGET_FILE_DIR:tdlua>")
            set_tests_properties(tdlua_rtc_offline PROPERTIES TIMEOUT 25)
            tdlua_enable_sanitizer_test_runtime(tdlua_rtc_offline)
            add_executable(tdlua_rtc_broadcast_test tests/rtc_broadcast_test.cpp src/media/rtc_broadcast.cpp)
            target_include_directories(tdlua_rtc_broadcast_test PRIVATE include)
            target_compile_features(tdlua_rtc_broadcast_test PRIVATE cxx_std_20)
            target_link_libraries(tdlua_rtc_broadcast_test PRIVATE Threads::Threads)
            tdlua_enable_sanitizers(tdlua_rtc_broadcast_test)
            add_test(NAME tdlua_rtc_broadcast COMMAND tdlua_rtc_broadcast_test)
            set_tests_properties(tdlua_rtc_broadcast PROPERTIES TIMEOUT 20)
            add_executable(tdlua_rtc_controller_test tests/rtc_controller_test.cpp
                tests/rtc_controller_sanitizer.cpp src/media/rtc_controller.cpp
                src/media/rtc_crypto.cpp src/media/rtc_broadcast.cpp src/media/runtime.cpp src/media/file_io.cpp)
            target_include_directories(tdlua_rtc_controller_test PRIVATE include)
            target_compile_features(tdlua_rtc_controller_test PRIVATE cxx_std_20)
            target_compile_definitions(tdlua_rtc_controller_test PRIVATE TDLUA_TESTING)
            target_link_libraries(tdlua_rtc_controller_test PRIVATE Threads::Threads)
            tdlua_enable_sanitizers(tdlua_rtc_controller_test)
            add_test(NAME tdlua_rtc_controller COMMAND tdlua_rtc_controller_test)
            set_tests_properties(tdlua_rtc_controller PROPERTIES TIMEOUT 30)
            add_executable(tdlua_media_runtime_test tests/media_runtime_test.cpp
                src/media/runtime.cpp src/media/file_io.cpp)
            target_include_directories(tdlua_media_runtime_test PRIVATE include)
            target_compile_features(tdlua_media_runtime_test PRIVATE cxx_std_20)
            target_compile_definitions(tdlua_media_runtime_test PRIVATE TDLUA_TESTING)
            target_link_libraries(tdlua_media_runtime_test PRIVATE Threads::Threads)
            tdlua_enable_sanitizers(tdlua_media_runtime_test)
            add_test(NAME tdlua_media_runtime COMMAND tdlua_media_runtime_test)
            set_tests_properties(tdlua_media_runtime PROPERTIES TIMEOUT 10)
            find_package(Python3 QUIET COMPONENTS Interpreter)
            if(Python3_Interpreter_FOUND)
                add_test(NAME tdlua_media_fifo COMMAND ${Python3_EXECUTABLE}
                    "${CMAKE_CURRENT_SOURCE_DIR}/tests/media_fifo.py"
                    "${TDLUA_LUA_EXECUTABLE}" "$<TARGET_FILE_DIR:tdlua>")
                set_tests_properties(tdlua_media_fifo PROPERTIES TIMEOUT 30)
                tdlua_enable_sanitizer_test_runtime(tdlua_media_fifo)
            endif()
        endif()
    endif()
    if(CMAKE_SYSTEM_NAME STREQUAL "Linux" AND TDLUA_LUA_EXECUTABLE
       AND NOT TDLUA_ENABLE_SANITIZERS)
        find_package(Python3 COMPONENTS Interpreter QUIET)
        if(Python3_Interpreter_FOUND)
            add_test(NAME tdlua_signals
                COMMAND ${Python3_EXECUTABLE} "${CMAKE_CURRENT_SOURCE_DIR}/tests/signals.py"
                    "${TDLUA_LUA_EXECUTABLE}" "$<TARGET_FILE_DIR:tdlua>")
            set_tests_properties(tdlua_signals PROPERTIES TIMEOUT 15)
        endif()
    endif()

endif()

# Apply the VM capability only to TDLua code. TDLib remains untouched.
foreach(target tdlua tdlua_userdata_constructor_test tdlua_lua51_wait_fault_test tdlua_lua51_managed_test tdlua_codec_test tdlua_managed_adapter_test tdlua_managed_cache_test
        tdlua_common_router_test
        tdlua_local_future_completion_test
        tdlua_hardening_common_test tdlua_managed_driver_test tdlua_fake_client_test
        tdlua_sync_execute_fake_test
        tdlua_composition_fake_test
        tdlua_composition_routing_fake_test
        tdlua_composition_native_fake_test
        tdlua_composition_routing_native_fake_test
        tdlua_sync_execute_owner_error_test
        tdlua_readiness_deadline_test tdlua_backend_readiness_test tdlua_internal_route_backend_test
        tdlua_simple_bot_example_test tdlua_async_demo_test
        tdlua_native_codec_test tdlua_native_decoder_safety_test
        tdlua_handler_binding_atomicity_test
        tdlua_model_benchmark)
    if(TARGET ${target})
        target_link_libraries(${target} PRIVATE tdlua_lua_runtime)
    endif()
endforeach()

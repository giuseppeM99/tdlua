# SPDX-License-Identifier: BSD-3-Clause
# This source set is the audio-device boundary used by the pinned tgcalls
# engine. I2 also uses the tg_owt video source/sink API directly.
function(tdlua_add_media target)
    if(NOT CMAKE_SYSTEM_NAME STREQUAL "Linux")
        message(FATAL_ERROR "TDLua media I/O is currently qualified on Linux")
    endif()
    set(TDLUA_TGCALLS_SOURCE_DIR "" CACHE PATH "Pinned tgcalls repository")
    set(TDLUA_TG_OWT_SOURCE_DIR "" CACHE PATH "Pinned tg_owt repository")
    find_package(Git REQUIRED)
    foreach(dep IN ITEMS TGCALLS TG_OWT)
        if(NOT IS_DIRECTORY "${TDLUA_${dep}_SOURCE_DIR}")
            message(FATAL_ERROR "Set TDLUA_${dep}_SOURCE_DIR to its pinned checkout")
        endif()
        execute_process(COMMAND "${GIT_EXECUTABLE}" -C "${TDLUA_${dep}_SOURCE_DIR}"
                        rev-parse HEAD OUTPUT_VARIABLE ${dep}_rev
                        OUTPUT_STRIP_TRAILING_WHITESPACE COMMAND_ERROR_IS_FATAL ANY)
        execute_process(COMMAND "${GIT_EXECUTABLE}" -C "${TDLUA_${dep}_SOURCE_DIR}"
                        status --porcelain --untracked-files=no OUTPUT_VARIABLE dirty
                        OUTPUT_STRIP_TRAILING_WHITESPACE COMMAND_ERROR_IS_FATAL ANY)
        if(dirty)
            message(FATAL_ERROR "Media dependency ${dep} has changes to tracked sources")
        endif()
    endforeach()
    if(NOT TGCALLS_rev STREQUAL "f0bffbb7ba91a4b95136f9bd9354d3eae9226b7a" OR
       NOT TG_OWT_rev STREQUAL "a9d098a8f126dff818889d56f4241d7d2aaac9c1")
        message(FATAL_ERROR "Unqualified media dependency revisions")
    endif()
    find_package(tg_owt CONFIG REQUIRED)
    install(FILES "${TDLUA_TGCALLS_SOURCE_DIR}/LICENSE"
        DESTINATION "${CMAKE_INSTALL_DATADIR}/licenses/tdlua" RENAME tgcalls-LGPL-3.0.txt)
    install(FILES "${TDLUA_TG_OWT_SOURCE_DIR}/LICENSE"
        DESTINATION "${CMAKE_INSTALL_DATADIR}/licenses/tdlua" RENAME tg_owt-WebRTC.txt)
    install(FILES "${TDLUA_TG_OWT_SOURCE_DIR}/src/PATENTS"
        DESTINATION "${CMAKE_INSTALL_DATADIR}/licenses/tdlua" RENAME tg_owt-WebRTC-PATENTS.txt)
    install(FILES "${TDLUA_TG_OWT_SOURCE_DIR}/src/third_party/libyuv/LICENSE"
        DESTINATION "${CMAKE_INSTALL_DATADIR}/licenses/tdlua" RENAME tg_owt-libyuv-BSD.txt)
    if(NOT TARGET tg_owt::tg_owt)
        message(FATAL_ERROR "Install the pinned tg_owt PIC build before configuring media")
    endif()
    add_library(tdlua_tgcalls_adm STATIC
        "${TDLUA_TGCALLS_SOURCE_DIR}/tgcalls/FakeAudioDeviceModule.cpp")
    set_target_properties(tdlua_tgcalls_adm PROPERTIES
        POSITION_INDEPENDENT_CODE ON CXX_VISIBILITY_PRESET hidden
        VISIBILITY_INLINES_HIDDEN ON)
    target_compile_features(tdlua_tgcalls_adm PRIVATE cxx_std_20)
    target_link_libraries(tdlua_tgcalls_adm PUBLIC tg_owt::tg_owt)
    target_include_directories(tdlua_tgcalls_adm SYSTEM PUBLIC "${TDLUA_TGCALLS_SOURCE_DIR}")

    target_sources(${target} PRIVATE
        src/media/runtime.cpp src/media/file_io.cpp src/media/binding.cpp src/media/tgcalls.cpp)
    target_compile_features(${target} PRIVATE cxx_std_20)
    target_compile_definitions(${target} PUBLIC TDLUA_MEDIA_ENABLED)
    target_link_libraries(${target} PRIVATE tdlua_tgcalls_adm)
    # The pinned SDK advertises its full RTC/Broadcast dependency graph.
    # This profile links only the dependencies used by its source set.
    target_link_options(${target} PRIVATE
        "LINKER:--as-needed"
        "LINKER:--exclude-libs,libtdlua_tgcalls_adm.a:libtg_owt.a"
        "LINKER:-Map,${CMAKE_CURRENT_BINARY_DIR}/tdlua-media.map")
    if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
        set_source_files_properties(src/media/tgcalls.cpp PROPERTIES COMPILE_OPTIONS
            "-fvisibility=hidden;-fvisibility-inlines-hidden;-fno-sanitize=vptr")
    endif()
endfunction()

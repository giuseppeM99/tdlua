# SPDX-License-Identifier: BSD-3-Clause
# Desktop's Linux tgcalls source set, qualified against the pinned tg_owt SDK.
function(tdlua_add_static_ffmpeg)
    set(TDLUA_FFMPEG_ROOT "" CACHE PATH "Pinned static PIC FFmpeg SDK for the Linux release profile")
    if(NOT IS_DIRECTORY "${TDLUA_FFMPEG_ROOT}/include/libavcodec")
        message(FATAL_ERROR "Set TDLUA_FFMPEG_ROOT to the SDK from tools/release/build-ffmpeg.sh")
    endif()

    # Prebuilt tg_owt exports libav link entries from its SDK host. Replace
    # those entries without editing the installed package or its ABI.
    get_target_property(owt_libraries tg_owt::tg_owt INTERFACE_LINK_LIBRARIES)
    list(FILTER owt_libraries EXCLUDE REGEX "(^|/)lib(avformat|avcodec|avutil|swresample|swscale)\\.")
    set_property(TARGET tg_owt::tg_owt PROPERTY INTERFACE_LINK_LIBRARIES "${owt_libraries}")

    add_library(tdlua_ffmpeg INTERFACE)
    target_include_directories(tdlua_ffmpeg SYSTEM INTERFACE "${TDLUA_FFMPEG_ROOT}/include")
    foreach(component IN ITEMS avformat avcodec swscale swresample avutil)
        set(archive "${TDLUA_FFMPEG_ROOT}/lib/lib${component}.a")
        if(NOT EXISTS "${archive}")
            message(FATAL_ERROR "Missing static PIC FFmpeg archive ${archive}")
        endif()
        target_link_libraries(tdlua_ffmpeg INTERFACE "${archive}")
        target_link_options(tdlua_ffmpeg INTERFACE "LINKER:--exclude-libs,lib${component}.a")
    endforeach()
    target_link_libraries(tdlua_ffmpeg INTERFACE Threads::Threads m)

    foreach(license IN ITEMS LGPLv2.1 GPLv2 LGPLv3 GPLv3)
        install(FILES "${TDLUA_FFMPEG_ROOT}/share/licenses/ffmpeg/COPYING.${license}"
            DESTINATION "${CMAKE_INSTALL_DATADIR}/licenses/tdlua" RENAME "FFmpeg-COPYING.${license}")
    endforeach()
endfunction()

function(tdlua_add_tgcalls)
    find_package(OpenSSL REQUIRED)
    find_package(ZLIB REQUIRED)
    if(TDLUA_LINUX_RELEASE)
        tdlua_add_static_ffmpeg()
        set(av_target tdlua_ffmpeg)
    else()
        find_package(PkgConfig REQUIRED)
        pkg_check_modules(TDLUA_RTC_AV REQUIRED IMPORTED_TARGET
            libavcodec libavformat libavutil libswresample)
        set(av_target PkgConfig::TDLUA_RTC_AV)
    endif()
    find_library(TDLUA_RNNOISE_LIBRARY NAMES rnnoise REQUIRED)
    find_path(TDLUA_RNNOISE_INCLUDE_DIR NAMES rnnoise.h REQUIRED)

    file(GLOB_RECURSE sources CONFIGURE_DEPENDS
        "${TDLUA_TGCALLS_SOURCE_DIR}/tgcalls/*.cpp")
    list(FILTER sources EXCLUDE REGEX
        "/platform/(android|darwin|uwp|fake)/|/v2_4_0_0/|/v2wasm/|/reference/")
    list(FILTER sources EXCLUDE REGEX
        "(Test|FakeVideoTrackSource|ThreadLocalObject|GroupInstanceReferenceImpl|InstanceV2CompatImpl|SignalingTranslator|DesktopInterface)[.]cpp$")
    # FFmpeg may replace and free the custom AVIO buffer. The pinned source
    # passes vector storage, so compile a local compatibility copy with the
    # allocator and ownership required by avio_alloc_context.
    set(avio_source "${TDLUA_TGCALLS_SOURCE_DIR}/tgcalls/group/AVIOContextImpl.cpp")
    file(READ "${avio_source}" avio_text)
    set(old_allocation "    _buffer.resize(4 * 1024);\n    _context = avio_alloc_context(_buffer.data(), (int)_buffer.size(), 0, this, &AVIOContextImplRead, NULL, &AVIOContextImplSeek);")
    set(new_allocation "    auto *buffer = static_cast<unsigned char *>(av_malloc(4 * 1024));\n    if (!buffer) throw std::bad_alloc();\n    _context = avio_alloc_context(buffer, 4 * 1024, 0, this, &AVIOContextImplRead, NULL, &AVIOContextImplSeek);\n    if (!_context) { av_free(buffer); throw std::bad_alloc(); }")
    string(FIND "${avio_text}" "${old_allocation}" allocation_position)
    if(allocation_position EQUAL -1)
        message(FATAL_ERROR "Pinned AVIO source changed; review its buffer ownership")
    endif()
    string(REPLACE "${old_allocation}" "${new_allocation}" avio_text "${avio_text}")
    string(REPLACE "    avio_context_free(&_context);" "    av_freep(&_context->buffer);\n    avio_context_free(&_context);" avio_text "${avio_text}")
    set(avio_copy "${CMAKE_CURRENT_BINARY_DIR}/AVIOContextImpl-compatible.cpp")
    file(WRITE "${avio_copy}" "${avio_text}")
    list(REMOVE_ITEM sources "${avio_source}")
    list(APPEND sources "${avio_copy}")
    add_library(tdlua_tgcalls STATIC ${sources})
    target_include_directories(tdlua_tgcalls PRIVATE "${TDLUA_TGCALLS_SOURCE_DIR}/tgcalls/group")
    set_target_properties(tdlua_tgcalls PROPERTIES
        POSITION_INDEPENDENT_CODE ON CXX_VISIBILITY_PRESET hidden
        VISIBILITY_INLINES_HIDDEN ON)
    target_compile_features(tdlua_tgcalls PUBLIC cxx_std_20)
    target_compile_definitions(tdlua_tgcalls PUBLIC
        TGCALLS_USE_STD_OPTIONAL ABSL_ALLOCATOR_NOTHROW=1 HAVE_SCTP)
    target_compile_options(tdlua_tgcalls PRIVATE -Wno-deprecated-declarations)
    target_include_directories(tdlua_tgcalls SYSTEM PUBLIC
        "${TDLUA_TGCALLS_SOURCE_DIR}" "${TDLUA_TGCALLS_SOURCE_DIR}/tgcalls"
        "${TDLUA_RNNOISE_INCLUDE_DIR}")
    target_link_libraries(tdlua_tgcalls PUBLIC tg_owt::tg_owt PRIVATE
        OpenSSL::SSL OpenSSL::Crypto ${av_target}
        "${TDLUA_RNNOISE_LIBRARY}" ZLIB::ZLIB Threads::Threads ${CMAKE_DL_LIBS})
endfunction()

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
    foreach(component IN ITEMS common_audio/third_party/ooura common_audio/third_party/spl_sqrt_floor
        third_party/pffft rtc_base/third_party/sigslot rtc_base/third_party/base64
        modules/third_party/g711 modules/third_party/g722 modules/third_party/fft)
        string(REPLACE "/" "-" component_notice "${component}")
        install(FILES "${TDLUA_TG_OWT_SOURCE_DIR}/src/${component}/LICENSE"
            DESTINATION "${CMAKE_INSTALL_DATADIR}/licenses/tdlua" RENAME "tg_owt-${component_notice}-LICENSE.txt")
    endforeach()
    if(NOT TARGET tg_owt::tg_owt)
        message(FATAL_ERROR "Install the pinned tg_owt PIC build before configuring media")
    endif()
    tdlua_add_tgcalls()

    target_sources(${target} PRIVATE
        src/media/runtime.cpp src/media/file_io.cpp src/media/binding.cpp src/media/tgcalls.cpp
        src/media/rtc_engine.cpp src/media/rtc_controller.cpp src/media/rtc_crypto.cpp src/media/rtc_broadcast.cpp)
    if(TDLUA_BUILD_TESTS)
        target_sources(${target} PRIVATE tests/rtc_controller_test.cpp)
    endif()
    target_compile_features(${target} PRIVATE cxx_std_20)
    target_compile_definitions(${target} PUBLIC TDLUA_MEDIA_ENABLED)
    target_link_libraries(${target} PRIVATE tdlua_tgcalls)
    # The pinned SDK advertises its full RTC/Broadcast dependency graph.
    # This profile links only the dependencies used by its source set.
    target_link_options(${target} PRIVATE
        "LINKER:--as-needed"
        "LINKER:--exclude-libs,libtdlua_tgcalls.a:libtg_owt.a"
        "LINKER:-Map,${CMAKE_CURRENT_BINARY_DIR}/tdlua-media.map")
    if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
        set_source_files_properties(src/media/tgcalls.cpp src/media/rtc_engine.cpp src/media/rtc_controller.cpp PROPERTIES COMPILE_OPTIONS
            "-fvisibility=hidden;-fvisibility-inlines-hidden;-fno-sanitize=vptr")
    endif()
endfunction()

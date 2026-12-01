cmake_minimum_required(VERSION 3.20)
project(nnstream_host LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if(NOT WIN32)
    message(FATAL_ERROR "nnstream_host targets Windows x64 only.")
endif()

# Statically link MSVC CRT (/MT) so nnstream-host.exe is a 100% standalone portable binary
# and never crashes on Windows machines with older MSVCP140.dll (< 14.40 std::mutex ABI change).
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")

add_subdirectory(${CMAKE_CURRENT_SOURCE_DIR}/../shared ${CMAKE_BINARY_DIR}/shared)

if(POLICY CMP0135)
    cmake_policy(SET CMP0135 NEW)
endif()

include(FetchContent)

function(nn_fetch_archive name url marker_relpath out_src_var)
    set(_src_dir "${CMAKE_BINARY_DIR}/_deps/${name}-src")
    if(NOT EXISTS "${_src_dir}/${marker_relpath}")
        message(STATUS "Downloading ${name} from ${url} ...")
        FetchContent_Populate(
            ${name}
            QUIET
            URL "${url}"
            SOURCE_DIR "${_src_dir}"
            SUBBUILD_DIR "${CMAKE_BINARY_DIR}/_deps/${name}-subbuild"
            BINARY_DIR "${CMAKE_BINARY_DIR}/_deps/${name}-build"
        )
    endif()
    set(${out_src_var} "${_src_dir}" PARENT_SCOPE)
endfunction()

# Prefer local third_party/AMF headers synced from Mac; fallback to archive download if absent.
option(NN_FETCH_AMF "Fetch AMD AMF SDK headers automatically" ON)
set(NN_AMF_INCLUDE_DIR "" CACHE PATH "Optional local path to AMF/amf/public/include")

if(NN_AMF_INCLUDE_DIR STREQUAL "" AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/../third_party/AMF/amf/public/include/core/Factory.h")
    set(NN_AMF_INCLUDE_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../third_party/AMF/amf/public/include")
endif()

if(NN_AMF_INCLUDE_DIR STREQUAL "" AND NN_FETCH_AMF)
    nn_fetch_archive(
        amf_sdk
        "https://github.com/GPUOpen-LibrariesAndSDKs/AMF/archive/refs/tags/v1.4.35.tar.gz"
        "amf/public/include/core/Factory.h"
        _nn_amf_src
    )
    set(NN_AMF_INCLUDE_DIR "${_nn_amf_src}/amf/public/include")
endif()

# Prefer local third_party/oneVPL headers synced from Mac; fallback to archive download if absent.
option(NN_FETCH_ONEVPL "Fetch Intel oneVPL SDK headers automatically" ON)
set(NN_ONEVPL_INCLUDE_DIR "" CACHE PATH "Optional local path to oneVPL/api")

if(NN_ONEVPL_INCLUDE_DIR STREQUAL "" AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/../third_party/oneVPL/api/vpl/mfx.h")
    set(NN_ONEVPL_INCLUDE_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../third_party/oneVPL/api")
endif()

if(NN_ONEVPL_INCLUDE_DIR STREQUAL "" AND NN_FETCH_ONEVPL)
    nn_fetch_archive(
        onevpl_sdk
        "https://github.com/intel/libvpl/archive/refs/tags/v2.13.0.tar.gz"
        "api/vpl/mfx.h"
        _nn_onevpl_src
    )
    set(NN_ONEVPL_INCLUDE_DIR "${_nn_onevpl_src}/api")
endif()

# Prefer local third_party/nv-codec-headers synced from Mac; fallback to archive download if absent.
option(NN_FETCH_NVENC "Fetch FFmpeg nv-codec-headers automatically" ON)
set(NN_NVENC_INCLUDE_DIR "" CACHE PATH "Optional local path to nv-codec-headers/include")

if(NN_NVENC_INCLUDE_DIR STREQUAL "" AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/../third_party/nv-codec-headers/include/ffnvcodec/nvEncodeAPI.h")
    set(NN_NVENC_INCLUDE_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../third_party/nv-codec-headers/include")
endif()

if(NN_NVENC_INCLUDE_DIR STREQUAL "" AND NN_FETCH_NVENC)
    nn_fetch_archive(
        nv_codec_headers
        "https://github.com/FFmpeg/nv-codec-headers/archive/refs/tags/n12.1.14.0.tar.gz"
        "include/ffnvcodec/nvEncodeAPI.h"
        _nn_nvenc_src
    )
    set(NN_NVENC_INCLUDE_DIR "${_nn_nvenc_src}/include")
endif()

# Optional ViGEmClient for virtual Xbox 360 gamepad passthrough
# Prefer local third_party/ViGEmClient synced from Mac; fallback to FetchContent if absent.
option(NN_ENABLE_VIGEM "Enable ViGEmBus virtual Xbox 360 controller support" ON)
option(NN_FETCH_VIGEM "Fetch ViGEmClient automatically when absent in third_party/" ON)
set(NN_VIGEM_DIR "" CACHE PATH "Optional local path to ViGEmClient source directory")

add_executable(nnstream-host WIN32
    src/main.cpp
    src/audio_capture.cpp
    src/clipboard_text.cpp
    src/display_manager.cpp
    src/dxgi_capture.cpp
    src/hdr_converter.cpp
    src/host_ipc.cpp
    src/amf_encoder.cpp
    src/nvenc_encoder.cpp
    src/qsv_encoder.cpp
    src/video_encoder_factory.cpp
    src/input_injector.cpp
    src/net_server.cpp
    src/service_host.cpp
    src/tray_app.cpp
    res/app.rc
)
set_source_files_properties(res/app.rc PROPERTIES
    OBJECT_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/res/nnstream.ico"
)

target_link_libraries(nnstream-host PRIVATE
    nnstream_shared
    d3d11
    d3dcompiler
    dxgi
    dxguid
    ws2_32
    iphlpapi
    winmm
    avrt
    ole32
    uuid
    setupapi
    user32
    gdi32
    shell32
    advapi32
    wtsapi32
    userenv
)

target_compile_definitions(nnstream-host PRIVATE
    WIN32_LEAN_AND_MEAN
    NOMINMAX
    UNICODE
    _UNICODE
)

if(EXISTS "${NN_AMF_INCLUDE_DIR}/core/Factory.h")
    target_include_directories(nnstream-host PRIVATE "${NN_AMF_INCLUDE_DIR}")
    target_compile_definitions(nnstream-host PRIVATE NN_HAS_AMF=1)
    message(STATUS "AMD AMF SDK enabled: ${NN_AMF_INCLUDE_DIR}")
else()
    target_compile_definitions(nnstream-host PRIVATE NN_HAS_AMF=0)
    message(WARNING "AMD AMF headers not found; building without AMF hardware encoder.")
endif()

if(EXISTS "${NN_ONEVPL_INCLUDE_DIR}/vpl/mfx.h")
    target_include_directories(nnstream-host PRIVATE "${NN_ONEVPL_INCLUDE_DIR}")
    target_compile_definitions(nnstream-host PRIVATE NN_HAS_ONEVPL=1)
    message(STATUS "Intel oneVPL SDK enabled: ${NN_ONEVPL_INCLUDE_DIR}")
else()
    target_compile_definitions(nnstream-host PRIVATE NN_HAS_ONEVPL=0)
    message(WARNING "Intel oneVPL headers not found; building without QSV hardware encoder.")
endif()

if(EXISTS "${NN_NVENC_INCLUDE_DIR}/ffnvcodec/nvEncodeAPI.h")
    target_include_directories(nnstream-host PRIVATE "${NN_NVENC_INCLUDE_DIR}")
    target_compile_definitions(nnstream-host PRIVATE NN_HAS_NVENC=1)
    message(STATUS "NVIDIA NVENC headers enabled: ${NN_NVENC_INCLUDE_DIR}")
else()
    target_compile_definitions(nnstream-host PRIVATE NN_HAS_NVENC=0)
    message(WARNING "NVIDIA nv-codec-headers not found; building without NVENC hardware encoder.")
endif()

if(NN_ENABLE_VIGEM)
    if(NN_VIGEM_DIR STREQUAL "" AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/../third_party/ViGEmClient/CMakeLists.txt")
        set(NN_VIGEM_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../third_party/ViGEmClient")
    endif()

    if(NN_VIGEM_DIR STREQUAL "" AND NN_FETCH_VIGEM)
        nn_fetch_archive(
            vigem_client
            "https://github.com/nefarius/ViGEmClient/archive/b66d02d57e32cc8595369c53418b843e958649b4.tar.gz"
            "CMakeLists.txt"
            _nn_vigem_src
        )
        set(NN_VIGEM_DIR "${_nn_vigem_src}")
    endif()

    if(EXISTS "${NN_VIGEM_DIR}/CMakeLists.txt")
        add_subdirectory("${NN_VIGEM_DIR}" "${CMAKE_BINARY_DIR}/vigem" EXCLUDE_FROM_ALL)
        target_link_libraries(nnstream-host PRIVATE ViGEmClient::ViGEmClient)
        target_compile_definitions(nnstream-host PRIVATE NN_HAS_VIGEM=1)
        message(STATUS "ViGEmClient enabled: ${NN_VIGEM_DIR}")
    else()
        target_compile_definitions(nnstream-host PRIVATE NN_HAS_VIGEM=0)
        message(WARNING "ViGEmClient not found; building without gamepad injection.")
    endif()
else()
    target_compile_definitions(nnstream-host PRIVATE NN_HAS_VIGEM=0)
endif()

if(MSVC)
    target_compile_options(nnstream-host PRIVATE /W4 /permissive- /utf-8)
endif()

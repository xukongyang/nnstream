cmake_minimum_required(VERSION 3.20)
project(nnstream_client LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if(NOT WIN32)
    message(FATAL_ERROR "nnstream_client targets Windows x64 only.")
endif()

# Statically link MSVC CRT (/MT): standalone exe, same rationale as host-win.
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")

add_subdirectory(${CMAKE_CURRENT_SOURCE_DIR}/../shared ${CMAKE_BINARY_DIR}/shared)

# Pure-logic and session modules shared by the GUI executable and the unit tests.
add_library(nnstream_client_core STATIC
    src/cli.cpp
    src/input.cpp
    src/json_min.cpp
    src/layout.cpp
    src/log.cpp
    src/messages.cpp
    src/parse_util.cpp
    src/session.cpp
    src/settings.cpp
)
target_link_libraries(nnstream_client_core PUBLIC nnstream_shared)
target_include_directories(nnstream_client_core PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_compile_definitions(nnstream_client_core PUBLIC
    WIN32_LEAN_AND_MEAN NOMINMAX UNICODE _UNICODE
)
if(MSVC)
    target_compile_options(nnstream_client_core PRIVATE /W4 /permissive- /utf-8)
endif()

add_executable(nnstream-client WIN32
    src/main.cpp
    src/app.cpp
    src/app_window.cpp
    src/audio_sink.cpp
    src/stream_window.cpp
    src/video_decoder.cpp
    src/video_renderer.cpp
    res/app.rc
)
# rc.exe's #include of main_dialog.rc is invisible to Ninja's dependency scan: without this the
# dialog template silently stays stale in the exe after it is edited (it did exactly that once).
set_source_files_properties(res/app.rc PROPERTIES
    OBJECT_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/../host-win/res/nnstream.ico;${CMAKE_CURRENT_SOURCE_DIR}/res/main_dialog.rc"
)
# The resource compiler reads the UTF-16 dialog script; keep rc.exe from guessing.
set(CMAKE_RC_FLAGS "${CMAKE_RC_FLAGS}")

target_include_directories(nnstream-client PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/res
)
target_link_libraries(nnstream-client PRIVATE
    nnstream_client_core
    d3d11 dxgi dxguid d2d1 dwrite
    mfplat mf mfuuid
    ole32 ws2_32 mmdevapi
    user32 gdi32 shell32
)

if(MSVC)
    target_compile_options(nnstream-client PRIVATE /W4 /permissive- /utf-8)
endif()

# video_decoder.cpp / video_renderer.cpp are compiled directly into the tests (not via the core
# library) because they pull in Direct3D / Media Foundation, which only these tests need.
add_executable(nn_client_tests
    tests/test_client.cpp
    src/video_decoder.cpp
    src/video_renderer.cpp
)
target_link_libraries(nn_client_tests PRIVATE
    nnstream_client_core
    ws2_32 ole32 shell32 user32 gdi32
    d3d11 dxgi mfplat mf mfuuid
    d2d1 dwrite
)
if(MSVC)
    target_compile_options(nn_client_tests PRIVATE /W4 /permissive- /utf-8)
endif()

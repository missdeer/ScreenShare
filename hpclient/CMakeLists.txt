cmake_minimum_required(VERSION 3.20)
project(hpclient VERSION 0.1.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)
if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
    set(CMAKE_BUILD_TYPE Release CACHE STRING "Build type" FORCE)
endif()

find_package(FFMPEG REQUIRED)
find_path(FFNVCODEC_INCLUDE_DIR ffnvcodec/dynlink_loader.h REQUIRED)
find_path(VPL_INCLUDE_DIR vpl/mfxdispatcher.h
    HINTS "$ENV{VPL_ROOT}/include" "$ENV{LOCALAPPDATA}/Intel/libvpl-2.17.0/api")
if(NOT VPL_INCLUDE_DIR)
    include(FetchContent)
    FetchContent_Declare(libvpl
        URL https://codeload.github.com/intel/libvpl/tar.gz/refs/tags/v2.17.0
        URL_HASH SHA512=4bf891a575541412b1f07d3ac85550e66026bc513996ad76685cb222eb312c496de8bd2a4715739f377dcd2650e91a998b66ef0383f74741a7d7422ffd7b56fa
        SOURCE_SUBDIR api/vpl)
    FetchContent_MakeAvailable(libvpl)
    set(VPL_INCLUDE_DIR "${libvpl_SOURCE_DIR}/api")
endif()
find_package(OpenSSL REQUIRED COMPONENTS Crypto)
find_package(ZLIB REQUIRED)

configure_file(version.h.in "${CMAKE_CURRENT_BINARY_DIR}/version.h" @ONLY)

add_executable(hpclient WIN32
    main.cpp
    clipboard.cpp
    input.cpp
    crypto.cpp
    offer.cpp
    media.cpp
    qsv.cpp
    renderer.cpp
    hpclient.rc
)

# templates.h, dh_vector.h and hpclient.ico are checked in (regenerate with gen_*.py).
target_compile_definitions(hpclient PRIVATE NOMINMAX _CRT_SECURE_NO_WARNINGS)
target_compile_options(hpclient PRIVATE $<$<CXX_COMPILER_ID:MSVC>:/utf-8>)
target_include_directories(hpclient PRIVATE ${CMAKE_CURRENT_BINARY_DIR} ${FFMPEG_INCLUDE_DIRS} ${FFNVCODEC_INCLUDE_DIR} ${VPL_INCLUDE_DIR})
target_link_directories(hpclient PRIVATE ${FFMPEG_LIBRARY_DIRS})
target_link_libraries(hpclient PRIVATE ws2_32 bcrypt ole32 shell32 user32 gdi32 d3d11 dxgi d3dcompiler
    OpenSSL::Crypto ZLIB::ZLIB ${FFMPEG_LIBRARIES})

enable_testing()
add_test(NAME selfcheck COMMAND hpclient --selfcheck)

cmake_minimum_required(VERSION 3.20)
project(hpclient LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)
if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
    set(CMAKE_BUILD_TYPE Release CACHE STRING "Build type" FORCE)
endif()

find_package(FFMPEG REQUIRED)
find_path(FFNVCODEC_INCLUDE_DIR ffnvcodec/dynlink_loader.h REQUIRED)
find_package(OpenSSL REQUIRED COMPONENTS Crypto)
find_package(ZLIB REQUIRED)

add_executable(hpclient
    main.cpp
    clipboard.cpp
    input.cpp
    crypto.cpp
    offer.cpp
    media.cpp
    renderer.cpp
)

# templates.h and dh_vector.h are checked in (regenerate with gen_templates.py / gen_dhvec.py).
target_compile_definitions(hpclient PRIVATE NOMINMAX _CRT_SECURE_NO_WARNINGS)
target_compile_options(hpclient PRIVATE $<$<CXX_COMPILER_ID:MSVC>:/utf-8>)
target_include_directories(hpclient PRIVATE ${FFMPEG_INCLUDE_DIRS} ${FFNVCODEC_INCLUDE_DIR})
target_link_directories(hpclient PRIVATE ${FFMPEG_LIBRARY_DIRS})
target_link_libraries(hpclient PRIVATE ws2_32 bcrypt ole32 user32 gdi32 d3d11 dxgi d3dcompiler
    OpenSSL::Crypto ZLIB::ZLIB ${FFMPEG_LIBRARIES})

enable_testing()
add_test(NAME selfcheck COMMAND hpclient --selfcheck)

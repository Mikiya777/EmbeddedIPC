cmake_minimum_required(VERSION 3.16)

project(EmbeddedIPC
    VERSION 0.1.0
    LANGUAGES CXX
)

if(NOT CMAKE_SYSTEM_NAME STREQUAL "Linux")
    message(FATAL_ERROR "EmbeddedIPC Capture requires Linux. Use scripts/build.sh.")
endif()

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

add_library(embeddedipc_capture STATIC
    src/capture/v4l2_capture.cpp
)
target_include_directories(embeddedipc_capture PUBLIC include)

add_executable(ipc_test main.cpp)
target_link_libraries(ipc_test PRIVATE embeddedipc_capture)

if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(embeddedipc_capture PRIVATE -Wall -Wextra -Wpedantic)
    target_compile_options(ipc_test PRIVATE -Wall -Wextra -Wpedantic)
endif()

option(EMBEDDEDIPC_ENABLE_MPP "Build the Rockchip MPP encoder and CLI" OFF)
if(EMBEDDEDIPC_ENABLE_MPP)
    list(APPEND CMAKE_MODULE_PATH "${CMAKE_CURRENT_SOURCE_DIR}/cmake")
    find_package(RockchipMPP REQUIRED)
    find_package(Threads REQUIRED)

    add_library(embeddedipc_encoder STATIC src/encoder/mpp_h264_encoder.cpp)
    target_include_directories(embeddedipc_encoder PUBLIC include)
    target_link_libraries(embeddedipc_encoder PRIVATE Rockchip::MPP Threads::Threads)

    add_executable(ipc_encode tools/nv12_encode.cpp)
    target_link_libraries(ipc_encode PRIVATE embeddedipc_encoder)
    # The SDK mount belongs to the build container. The board uses its system MPP.
    set_target_properties(ipc_encode PROPERTIES SKIP_BUILD_RPATH TRUE)

    if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
        target_compile_options(embeddedipc_encoder PRIVATE -Wall -Wextra -Wpedantic)
        target_compile_options(ipc_encode PRIVATE -Wall -Wextra -Wpedantic)
    endif()
endif()

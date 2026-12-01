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

add_executable(ipc_capture_fixture tools/capture_fixture.cpp)
target_link_libraries(ipc_capture_fixture PRIVATE embeddedipc_capture)

if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(embeddedipc_capture PRIVATE -Wall -Wextra -Wpedantic)
    target_compile_options(ipc_test PRIVATE -Wall -Wextra -Wpedantic)
    target_compile_options(ipc_capture_fixture PRIVATE -Wall -Wextra -Wpedantic)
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

if(EMBEDDEDIPC_ENABLE_MPP)
    add_library(embeddedipc_storage STATIC src/storage/h264_file_writer.cpp)
    target_include_directories(embeddedipc_storage PUBLIC include)
    # GCC 8 in the Debian 10 toolchain requires this for std::filesystem.
    if(CMAKE_CXX_COMPILER_ID STREQUAL "GNU" AND
       CMAKE_CXX_COMPILER_VERSION VERSION_LESS 9)
        target_link_libraries(embeddedipc_storage PRIVATE stdc++fs)
    endif()

    add_library(embeddedipc_pipeline STATIC src/pipeline/recording_pipeline.cpp)
    target_include_directories(embeddedipc_pipeline PUBLIC include)
    target_link_libraries(embeddedipc_pipeline PUBLIC embeddedipc_capture
        embeddedipc_encoder embeddedipc_storage PRIVATE Threads::Threads)

    add_executable(ipc_record tools/ipc_record.cpp)
    target_link_libraries(ipc_record PRIVATE embeddedipc_pipeline)
    set_target_properties(ipc_record PROPERTIES SKIP_BUILD_RPATH TRUE)
    if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
        foreach(record_target embeddedipc_storage embeddedipc_pipeline ipc_record)
            target_compile_options(${record_target} PRIVATE -Wall -Wextra -Wpedantic)
        endforeach()
    endif()
endif()

include(CTest)
if(BUILD_TESTING)
    find_package(Threads REQUIRED)
    add_executable(pipeline_queue_test test/pipeline_queue_test.cpp)
    target_include_directories(pipeline_queue_test PRIVATE src/pipeline)
    target_link_libraries(pipeline_queue_test PRIVATE Threads::Threads)
    add_test(NAME pipeline_queue_test COMMAND pipeline_queue_test)
    find_package(Python3 COMPONENTS Interpreter QUIET)
    if(Python3_Interpreter_FOUND)
        add_test(NAME encode_analysis_test
            COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/test/encode_analysis_test.py")
    endif()
endif()
if(BUILD_TESTING AND EMBEDDEDIPC_ENABLE_MPP)
    add_executable(storage_failure_test test/storage_failure_test.cpp)
    target_link_libraries(storage_failure_test PRIVATE embeddedipc_storage)
    add_test(NAME storage_failure_test COMMAND storage_failure_test)
endif()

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
option(EMBEDDEDIPC_ENABLE_RTMP "Build the FFmpeg RTMP and RTSP preview outputs" OFF)
include(CTest)
if(EMBEDDEDIPC_ENABLE_MPP OR EMBEDDEDIPC_ENABLE_RTMP OR BUILD_TESTING)
    find_package(Threads REQUIRED)
endif()
if(EMBEDDEDIPC_ENABLE_MPP OR BUILD_TESTING)
    add_library(embeddedipc_outputs STATIC
        src/pipeline/output_session.cpp
        src/pipeline/recording_control.cpp)
    target_include_directories(embeddedipc_outputs PUBLIC include)
    target_link_libraries(embeddedipc_outputs PRIVATE Threads::Threads)
    if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
        target_compile_options(embeddedipc_outputs PRIVATE -Wall -Wextra -Wpedantic)
    endif()
endif()

if(EMBEDDEDIPC_ENABLE_RTMP OR BUILD_TESTING)
    add_library(embeddedipc_preview_sender STATIC src/preview/preview_sender.cpp)
    target_include_directories(embeddedipc_preview_sender PUBLIC include)
    target_link_libraries(embeddedipc_preview_sender PRIVATE Threads::Threads)
    if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
        target_compile_options(embeddedipc_preview_sender PRIVATE -Wall -Wextra -Wpedantic)
    endif()
endif()

if(EMBEDDEDIPC_ENABLE_RTMP)
    find_package(PkgConfig REQUIRED)
    pkg_check_modules(FFmpeg REQUIRED IMPORTED_TARGET
        libavformat>=58 libavcodec>=58 libavutil>=56)
    add_library(embeddedipc_preview STATIC src/preview/network_publisher.cpp)
    target_include_directories(embeddedipc_preview PUBLIC include)
    target_link_libraries(embeddedipc_preview PRIVATE PkgConfig::FFmpeg embeddedipc_preview_sender)
    if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
        target_compile_options(embeddedipc_preview PRIVATE -Wall -Wextra -Wpedantic)
    endif()
endif()
if(EMBEDDEDIPC_ENABLE_MPP OR BUILD_TESTING)
    add_library(embeddedipc_encoded_image STATIC src/encoder/encoded_image.cpp)
    target_include_directories(embeddedipc_encoded_image PUBLIC include)
    if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
        target_compile_options(embeddedipc_encoded_image PRIVATE -Wall -Wextra -Wpedantic)
    endif()
endif()
if(EMBEDDEDIPC_ENABLE_MPP)
    list(APPEND CMAKE_MODULE_PATH "${CMAKE_CURRENT_SOURCE_DIR}/cmake")
    find_package(RockchipMPP REQUIRED)

    add_library(embeddedipc_encoder STATIC src/encoder/mpp_video_encoder.cpp)
    target_include_directories(embeddedipc_encoder PUBLIC include)
    target_link_libraries(embeddedipc_encoder PRIVATE Rockchip::MPP Threads::Threads
        embeddedipc_encoded_image)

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
    add_library(embeddedipc_storage STATIC src/storage/elementary_stream_writer.cpp)
    target_include_directories(embeddedipc_storage PUBLIC include)
    # GCC 8 in the Debian 10 toolchain requires this for std::filesystem.
    if(CMAKE_CXX_COMPILER_ID STREQUAL "GNU" AND
       CMAKE_CXX_COMPILER_VERSION VERSION_LESS 9)
        target_link_libraries(embeddedipc_storage PRIVATE stdc++fs)
    endif()

    add_library(embeddedipc_pipeline STATIC src/pipeline/recording_pipeline.cpp)
    target_include_directories(embeddedipc_pipeline PUBLIC include)
    target_link_libraries(embeddedipc_pipeline PUBLIC embeddedipc_capture
        embeddedipc_encoder embeddedipc_storage
        PRIVATE embeddedipc_outputs Threads::Threads)

    add_executable(ipc_record tools/ipc_record.cpp tools/ipc_record_config.cpp)
    target_include_directories(ipc_record PRIVATE src/pipeline)
    target_link_libraries(ipc_record PRIVATE embeddedipc_pipeline)
    if(EMBEDDEDIPC_ENABLE_RTMP)
        target_sources(embeddedipc_pipeline PRIVATE src/pipeline/public_preview.cpp)
        target_compile_definitions(embeddedipc_pipeline PRIVATE EMBEDDEDIPC_ENABLE_NETWORK_PREVIEW=1)
        target_link_libraries(embeddedipc_pipeline PRIVATE embeddedipc_preview)
        target_compile_definitions(ipc_record PRIVATE EMBEDDEDIPC_ENABLE_NETWORK_PREVIEW=1)
        target_link_libraries(ipc_record PRIVATE PkgConfig::FFmpeg)
    endif()
    set_target_properties(ipc_record PROPERTIES SKIP_BUILD_RPATH TRUE)
    if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
        foreach(record_target embeddedipc_storage embeddedipc_pipeline ipc_record)
            target_compile_options(${record_target} PRIVATE -Wall -Wextra -Wpedantic)
        endforeach()
    endif()
endif()

if(BUILD_TESTING)
    add_executable(nv12_layout_test test/nv12_layout_test.cpp)
    target_include_directories(nv12_layout_test PRIVATE include)
    add_test(NAME nv12_layout_test COMMAND nv12_layout_test)

    add_executable(encoded_image_test test/encoded_image_test.cpp)
    target_include_directories(encoded_image_test PRIVATE src/encoder)
    target_link_libraries(encoded_image_test PRIVATE embeddedipc_encoded_image)
    add_test(NAME encoded_image_test COMMAND encoded_image_test)

    add_executable(preview_sender_test test/preview_sender_test.cpp)
    target_include_directories(preview_sender_test PRIVATE src/preview)
    target_link_libraries(preview_sender_test PRIVATE embeddedipc_preview_sender)
    add_test(NAME preview_sender_test COMMAND preview_sender_test)
    set_tests_properties(preview_sender_test PROPERTIES TIMEOUT 10)

    add_executable(recording_control_test test/recording_control_test.cpp)
    target_include_directories(recording_control_test PRIVATE src/pipeline)
    target_link_libraries(recording_control_test PRIVATE embeddedipc_outputs)
    add_test(NAME recording_control_test COMMAND recording_control_test)
    set_tests_properties(recording_control_test PROPERTIES TIMEOUT 10)

    add_executable(output_session_test test/output_session_test.cpp)
    target_include_directories(output_session_test PRIVATE src/pipeline)
    target_link_libraries(output_session_test PRIVATE embeddedipc_outputs)
    add_test(NAME output_session_test COMMAND output_session_test)
    set_tests_properties(output_session_test PROPERTIES TIMEOUT 10)

    add_executable(pipeline_queue_test test/pipeline_queue_test.cpp)
    target_include_directories(pipeline_queue_test PRIVATE src/pipeline)
    target_link_libraries(pipeline_queue_test PRIVATE Threads::Threads)
    add_test(NAME pipeline_queue_test COMMAND pipeline_queue_test)
    add_executable(ipc_record_config_test test/ipc_record_config_test.cpp tools/ipc_record_config.cpp)
    target_include_directories(ipc_record_config_test PRIVATE include src/pipeline tools)
    add_test(NAME ipc_record_config_test COMMAND ipc_record_config_test)
    find_package(Python3 COMPONENTS Interpreter QUIET)
    if(Python3_Interpreter_FOUND)
        add_test(NAME encode_analysis_test
            COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/test/encode_analysis_test.py")
        add_test(NAME public_preview_test
            COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/test/public_preview_test.py")
        add_test(NAME deploy_test
            COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/test/deploy_test.py")
    endif()
endif()
if(BUILD_TESTING AND EMBEDDEDIPC_ENABLE_MPP)
    add_executable(storage_failure_test test/storage_failure_test.cpp)
    target_link_libraries(storage_failure_test PRIVATE embeddedipc_storage)
    add_test(NAME storage_failure_test COMMAND storage_failure_test)
endif()

cmake_minimum_required(VERSION 3.20)
project(AdaptiveIntelligentFileTransfer VERSION 1.0.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

option(AIFTS_BUILD_TESTS "Build unit and integration tests" ON)
option(AIFTS_BUILD_DASHBOARD "Build Dear ImGui desktop dashboard" ON)

# Strict compiler warnings to catch subtle networking and lifetime bugs early.
if(MSVC)
    add_compile_options(/W4 /permissive-)
    add_compile_definitions(_CRT_SECURE_NO_WARNINGS NOMINMAX WIN32_LEAN_AND_MEAN)
else()
    add_compile_options(-Wall -Wextra -Wpedantic -Wno-unused-parameter)
endif()

find_package(Threads REQUIRED)

# Core networking, transfer, adaptive, and analytics library.
set(AIFTS_CORE_SOURCES
    src/common/logger.cpp
    src/common/protocol.cpp
    src/common/sha256.cpp
    src/network/socket.cpp
    src/network/tcp_transport.cpp
    src/network/udp_transport.cpp
    src/network/network_monitor.cpp
    src/network/netem_proxy.cpp
    src/transfer/chunk_manager.cpp
    src/transfer/session_manager.cpp
    src/transfer/transfer_engine.cpp
    src/adaptive/adaptive_engine.cpp
    src/analytics/metrics_collector.cpp
    src/client/transfer_client.cpp
    src/server/transfer_server.cpp
)

add_library(aifts_core STATIC ${AIFTS_CORE_SOURCES})
target_include_directories(aifts_core PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/include
)
target_link_libraries(aifts_core PUBLIC Threads::Threads)

if(WIN32)
    target_link_libraries(aifts_core PUBLIC ws2_32)
endif()

# Server executable
add_executable(aifts_server src/server/server_main.cpp)
target_link_libraries(aifts_server PRIVATE aifts_core)

# Client executable
add_executable(aifts_client src/client/client_main.cpp)
target_link_libraries(aifts_client PRIVATE aifts_core)

# Real-socket UDP impairment proxy for cross-platform netem-style testing
add_executable(aifts_netem_proxy src/network/netem_proxy_main.cpp)
target_link_libraries(aifts_netem_proxy PRIVATE aifts_core)

# Testing setup (GoogleTest)
if(AIFTS_BUILD_TESTS)
    enable_testing()
    include(FetchContent)
    find_package(GTest QUIET)
    if(NOT GTest_FOUND)
        FetchContent_Declare(
            googletest
            URL https://github.com/google/googletest/archive/refs/tags/v1.15.2.zip
            DOWNLOAD_EXTRACT_TIMESTAMP TRUE
        )
        set(gtest_force_shared_crt ON CACHE BOOL "" FORCE)
        FetchContent_MakeAvailable(googletest)
    endif()

    include(GoogleTest)

    add_executable(test_phase1_sockets tests/test_phase1_sockets.cpp)
    target_link_libraries(test_phase1_sockets PRIVATE aifts_core GTest::gtest_main)
    gtest_discover_tests(test_phase1_sockets)

    add_executable(test_phase2_chunk_transfer tests/test_phase2_chunk_transfer.cpp)
    target_link_libraries(test_phase2_chunk_transfer PRIVATE aifts_core GTest::gtest_main)
    gtest_discover_tests(test_phase2_chunk_transfer)

    add_executable(test_phase3_rudp_integrity tests/test_phase3_rudp_integrity.cpp)
    target_link_libraries(test_phase3_rudp_integrity PRIVATE aifts_core GTest::gtest_main)
    gtest_discover_tests(test_phase3_rudp_integrity)

    add_executable(test_phase4_network_monitor tests/test_phase4_network_monitor.cpp)
    target_link_libraries(test_phase4_network_monitor PRIVATE aifts_core GTest::gtest_main)
    gtest_discover_tests(test_phase4_network_monitor)

    add_executable(test_phase5_adaptive_engine tests/test_phase5_adaptive_engine.cpp)
    target_link_libraries(test_phase5_adaptive_engine PRIVATE aifts_core GTest::gtest_main)
    gtest_discover_tests(test_phase5_adaptive_engine)

    add_executable(test_phase6_analytics_perf tests/test_phase6_analytics_perf.cpp)
    target_link_libraries(test_phase6_analytics_perf PRIVATE aifts_core GTest::gtest_main)
    gtest_discover_tests(test_phase6_analytics_perf)

    add_executable(test_phase8_integration tests/test_phase8_integration.cpp)
    target_link_libraries(test_phase8_integration PRIVATE aifts_core GTest::gtest_main)
    gtest_discover_tests(test_phase8_integration)
endif()

# Desktop GUI Dashboard (Dear ImGui + SDL2 + OpenGL3)
if(AIFTS_BUILD_DASHBOARD)
    include(FetchContent)
    find_package(SDL2 QUIET)
    if(NOT SDL2_FOUND)
        FetchContent_Declare(
            SDL2
            URL https://github.com/libsdl-org/SDL/archive/refs/tags/release-2.30.11.zip
            DOWNLOAD_EXTRACT_TIMESTAMP TRUE
        )
        FetchContent_MakeAvailable(SDL2)
    endif()

    find_package(OpenGL REQUIRED)

    FetchContent_Declare(
        imgui
        URL https://github.com/ocornut/imgui/archive/refs/tags/v1.91.8.zip
        DOWNLOAD_EXTRACT_TIMESTAMP TRUE
    )
    FetchContent_MakeAvailable(imgui)

    add_library(aifts_imgui STATIC
        ${imgui_SOURCE_DIR}/imgui.cpp
        ${imgui_SOURCE_DIR}/imgui_demo.cpp
        ${imgui_SOURCE_DIR}/imgui_draw.cpp
        ${imgui_SOURCE_DIR}/imgui_tables.cpp
        ${imgui_SOURCE_DIR}/imgui_widgets.cpp
        ${imgui_SOURCE_DIR}/backends/imgui_impl_sdl2.cpp
        ${imgui_SOURCE_DIR}/backends/imgui_impl_opengl3.cpp
    )
    target_include_directories(aifts_imgui PUBLIC
        ${imgui_SOURCE_DIR}
        ${imgui_SOURCE_DIR}/backends
    )
    if(TARGET SDL2::SDL2)
        target_link_libraries(aifts_imgui PUBLIC SDL2::SDL2 OpenGL::GL)
    else()
        target_include_directories(aifts_imgui PUBLIC ${SDL2_INCLUDE_DIRS})
        target_link_libraries(aifts_imgui PUBLIC ${SDL2_LIBRARIES} OpenGL::GL)
    endif()

    add_executable(aifts_dashboard
        dashboard/dashboard_app.cpp
        dashboard/dashboard_main.cpp
    )
    target_include_directories(aifts_dashboard PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
    target_link_libraries(aifts_dashboard PRIVATE aifts_core aifts_imgui)
endif()

cmake_minimum_required(VERSION 3.25)

project(rdwallpapers LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
# Static C runtime, so rdwallpapers.exe runs without the Visual C++ Redistributable.
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")

find_package(nlohmann_json CONFIG REQUIRED)

add_library(rdwallpapers_core
    src/core/config.cpp
    src/core/overrides.cpp
    src/core/scanner.cpp
    src/core/deck.cpp
    src/core/layout.cpp
    src/core/compositor.cpp
    src/core/tick.cpp
    src/core/thumbnails.cpp
)
target_include_directories(rdwallpapers_core PUBLIC src)
target_link_libraries(rdwallpapers_core PUBLIC nlohmann_json::nlohmann_json)

if(WIN32)
    target_compile_definitions(rdwallpapers_core PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
    target_link_libraries(rdwallpapers_core PRIVATE ole32 windowscodecs mfplat mfreadwrite mfuuid)
else()
    message(FATAL_ERROR "rdWallpapers is a Windows-only application")
endif()

# A Windows (GUI) program, so starting it opens no console window.
add_executable(rdwallpapers WIN32 src/app/main.cpp src/app/wallpaper.cpp src/app/animator.cpp src/app/log.cpp src/app/rdwallpapers.rc src/app/rdwallpapers.manifest)
target_link_options(rdwallpapers PRIVATE /ENTRY:wmainCRTStartup)
target_compile_definitions(rdwallpapers PRIVATE UNICODE _UNICODE NOMINMAX WIN32_LEAN_AND_MEAN)
target_link_libraries(rdwallpapers PRIVATE rdwallpapers_core ole32 user32 shell32 d3d11 dxgi mfplat mfreadwrite mfuuid wtsapi32 dwmapi delayimp)
# Windows N editions have no Media Foundation; without this the program would not start there at all.
target_link_options(rdwallpapers PRIVATE /DELAYLOAD:mfplat.dll /DELAYLOAD:mfreadwrite.dll)

option(RDWALLPAPERS_BUILD_TESTS "Build the core unit tests" ON)
if(RDWALLPAPERS_BUILD_TESTS)
    enable_testing()
    add_executable(rdwallpapers_tests tests/core_tests.cpp)
    target_compile_definitions(rdwallpapers_tests PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN
        RDWALLPAPERS_TEST_DIR="${CMAKE_CURRENT_BINARY_DIR}/test-work")
    target_link_libraries(rdwallpapers_tests PRIVATE rdwallpapers_core)
    add_test(NAME rdwallpapers_core_tests COMMAND rdwallpapers_tests)
endif()

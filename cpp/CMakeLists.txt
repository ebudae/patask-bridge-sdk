cmake_minimum_required(VERSION 3.16)
project(patask_bridge_core VERSION 0.3.1 LANGUAGES CXX)

option(PATASK_BRIDGE_CORE_USE_CURL "Enable built-in libcurl HTTP transport on macOS/Linux" OFF)
option(PATASK_BRIDGE_CORE_BUILD_EXAMPLES "Build C++17 Core SDK smoke example" OFF)

add_library(patask_bridge_core INTERFACE)
add_library(patask::bridge_core ALIAS patask_bridge_core)

target_include_directories(patask_bridge_core
    INTERFACE
        $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
        $<INSTALL_INTERFACE:include>
)
target_compile_features(patask_bridge_core INTERFACE cxx_std_17)

if(WIN32)
    target_link_libraries(patask_bridge_core INTERFACE winhttp)
elseif(PATASK_BRIDGE_CORE_USE_CURL)
    find_package(CURL REQUIRED)
    target_compile_definitions(patask_bridge_core INTERFACE PATASK_CORE_USE_CURL=1)
    target_link_libraries(patask_bridge_core INTERFACE CURL::libcurl)
endif()

if(PATASK_BRIDGE_CORE_BUILD_EXAMPLES)
    add_executable(bridge_core_smoke examples/bridge_core_smoke.cpp)
    target_link_libraries(bridge_core_smoke PRIVATE patask::bridge_core)
endif()

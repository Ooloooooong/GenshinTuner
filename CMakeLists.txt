cmake_minimum_required(VERSION 3.20)
project(GenshinTuner LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

add_subdirectory(third_party/minhook)

add_library(GenshinTuner SHARED
    src/dllmain.cpp
    src/proxy_version.cpp
    src/config.cpp
    src/log.cpp
    src/hooks.cpp
)

target_include_directories(GenshinTuner PRIVATE
    include
    third_party/minhook/include
)

target_compile_definitions(GenshinTuner PRIVATE _CRT_SECURE_NO_WARNINGS UNICODE _UNICODE)
target_link_libraries(GenshinTuner PRIVATE minhook d3d11 dxgi winmm psapi)

set_target_properties(GenshinTuner PROPERTIES
    OUTPUT_NAME "version"
    PREFIX ""
)


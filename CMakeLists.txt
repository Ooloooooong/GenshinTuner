cmake_minimum_required(VERSION 3.20)
project(GenshinTuner LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

add_library(GenshinTuner SHARED
    src/dllmain.cpp
    src/proxy_version.cpp
    src/config.cpp
    src/log.cpp
    src/hooks.cpp
)

target_include_directories(GenshinTuner PRIVATE include)
target_compile_definitions(GenshinTuner PRIVATE _CRT_SECURE_NO_WARNINGS UNICODE _UNICODE)
target_link_libraries(GenshinTuner PRIVATE d3d11 dxgi winmm)

include(FetchContent)
FetchContent_Declare(
    minhook
    GIT_REPOSITORY https://github.com/TsudaKageyu/minhook.git
    GIT_TAG        v1.3.3
)
FetchContent_MakeAvailable(minhook)
target_link_libraries(GenshinTuner PRIVATE minhook)
target_include_directories(GenshinTuner PRIVATE ${minhook_SOURCE_DIR}/include)

set_target_properties(GenshinTuner PROPERTIES
    OUTPUT_NAME "version"
    PREFIX ""
)



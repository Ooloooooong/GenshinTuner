cmake_minimum_required(VERSION 3.20)
project(minhook C)

add_library(minhook STATIC
    src/buffer.c
    src/hook.c
    src/trampoline.c
    src/hde/hde64.c
)

target_include_directories(minhook PUBLIC
    include
    src
    src/hde
)

cmake_minimum_required(VERSION 3.16)

# Para compilar con devkitPro/WUT:
#   $DEVKITPRO/portlibs/wiiu/bin/powerpc-eabi-cmake -B build
#   cmake --build build
project(nativ_wiiu C)

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)

add_executable(nativ_wiiu
    src/main.c
    src/mem/vita_mem.c
    src/kernel/vita_kernel.c
    src/io/vita_io.c
    src/gfx/vita_gx2.c
    src/audio/vita_snd.c
    src/input/vita_vpad.c
)

target_include_directories(nativ_wiiu PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/include
)

target_compile_options(nativ_wiiu PRIVATE
    -O2
    -Wall
    -Wextra
)

# Integración con WUT (cuando se compila con el toolchain de Wii U)
if(DEFINED WUT_ROOT OR DEFINED ENV{DEVKITPRO})
    include("${WUT_ROOT}/share/wut.cmake" OPTIONAL)
    if(COMMAND wut_create_rpx)
        wut_create_rpx(nativ_wiiu)
    endif()
endif()

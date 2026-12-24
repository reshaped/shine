cmake_minimum_required(VERSION 3.20)
project(shine VERSION 0.1.0 LANGUAGES C ASM)

# Embedders can provide their existing SH4ZAM target. Standalone builds
# use a local checkout so configuring Shine never downloads dependencies.
if(NOT TARGET sh4zam)
    set(SH4ZAM "${CMAKE_CURRENT_SOURCE_DIR}/../sh4zam" CACHE PATH "SH4ZAM source directory")
    if(NOT EXISTS "${SH4ZAM}/CMakeLists.txt")
        message(FATAL_ERROR "Set -DSH4ZAM=/path/to/sh4zam or provide a sh4zam target")
    endif()
    add_subdirectory("${SH4ZAM}" sh4zam EXCLUDE_FROM_ALL)
endif()

# The SH-4's loops take floats in the registers that one calling convention has
# for them, and stop the build under any other. Say so before that, if the
# toolchain asks for another. This can't see options that the program or sh4zam
# adds, so it only warns. A library is enough to try it, for a toolchain may lack
# startup code.
function(shine_check_calls)
    include(CheckCSourceCompiles)
    set(CMAKE_TRY_COMPILE_TARGET_TYPE STATIC_LIBRARY)
    unset(SHINE_CALLS_MATCH CACHE) # the flags can be others than last time
    check_c_source_compiles("
        #if !defined(__sh__) || (defined(__SH4_SINGLE_ONLY__) && defined(__LITTLE_ENDIAN__))
        int matches;
        #else
        #error
        #endif" SHINE_CALLS_MATCH)
    if(NOT SHINE_CALLS_MATCH)
        message(WARNING "Shine and all that calls it need -ml -m4-single-only, and this toolchain "
                        "gives others. The build stops unless the program adds them")
    endif()
endfunction()
if(CMAKE_CROSSCOMPILING)
    shine_check_calls()
endif()

option(SHINE_OCRAM "Place the block workspace in SH-4 operand RAM" OFF)

function(shine_layer target)
    add_library(${target} STATIC ${ARGN})
    target_compile_features(${target} PUBLIC c_std_17)
    target_include_directories(${target} PUBLIC include)
    target_compile_definitions(${target} PRIVATE SHZ_SH4_DOT_FIPR)
    target_compile_options(${target} PRIVATE -O3 -ffast-math -ffp-contract=fast
        -ffreestanding -fno-strict-aliasing -ffunction-sections -fdata-sections)
endfunction()

shine_layer(shine_core src/core/actor.c src/core/mesh.c src/core/pipeline.c
    src/core/seams.c src/core/skin.c src/core/texture.c src/core/view.c
    src/core/volume.c src/core/world.c)
add_library(shine::core ALIAS shine_core)
target_link_libraries(shine_core PUBLIC sh4zam)
if(UNIX AND NOT CMAKE_CROSSCOMPILING)
    target_link_libraries(shine_core PUBLIC m)
endif()

shine_layer(shine_pvr src/pvr/actor.c src/pvr/draw.c src/pvr/frame.c
    src/pvr/hw_dc.c src/pvr/material.c src/pvr/points.c src/pvr/points.S
    src/pvr/pvr.c src/pvr/shadow.c
    src/pvr/sprites.c src/pvr/stage.c src/pvr/stream.c src/pvr/stream.S
    src/pvr/stream_clip.c src/pvr/tick.c src/pvr/world.c)
add_library(shine::pvr ALIAS shine_pvr)
add_library(shine::shine ALIAS shine_pvr)
target_link_libraries(shine_pvr PUBLIC shine_core)

if(SHINE_OCRAM)
    target_compile_definitions(shine_core PUBLIC SHINE_OCRAM)
endif()
include(cmake/ShineAssets.cmake)

if(CMAKE_SOURCE_DIR STREQUAL CMAKE_CURRENT_SOURCE_DIR AND NOT CMAKE_CROSSCOMPILING)
    include(CTest)
    if(BUILD_TESTING)
        find_package(Python3 3.9 REQUIRED COMPONENTS Interpreter)
        foreach(test IN ITEMS tiles hw_dc stream points stream_clip tick world runtime)
            add_executable(test_${test} tests/${test}.c)
            target_link_libraries(test_${test} PRIVATE shine::shine)
            # The test programs use assertions even in Release builds.
            target_compile_options(test_${test} PRIVATE -UNDEBUG -fno-strict-aliasing)
        endforeach()
        foreach(test IN ITEMS tiles hw_dc stream points stream_clip tick)
            add_test(NAME ${test} COMMAND test_${test})
        endforeach()
        add_test(NAME assets_and_runtime COMMAND "${Python3_EXECUTABLE}"
                 "${CMAKE_CURRENT_SOURCE_DIR}/tests/bake.py"
                 "$<TARGET_FILE:test_world>" "$<TARGET_FILE:test_runtime>")
    endif()
endif()

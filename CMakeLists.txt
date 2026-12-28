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

# The assembly takes float arguments in the registers selected by
# -ml -m4-single-only. Warn early if the toolchain omits those flags.
# The probe misses flags added by individual targets. Build a library
# so the check also works without startup code.
function(shine_check_sh4_abi)
    include(CheckCSourceCompiles)
    set(CMAKE_TRY_COMPILE_TARGET_TYPE STATIC_LIBRARY)
    unset(SHINE_SH4_ABI_MATCHES CACHE) # Recheck after a change of flags.
    check_c_source_compiles("
        #if !defined(__sh__) || (defined(__SH4_SINGLE_ONLY__) && defined(__LITTLE_ENDIAN__))
        int matches;
        #else
        #error
        #endif" SHINE_SH4_ABI_MATCHES)
    if(NOT SHINE_SH4_ABI_MATCHES)
        message(WARNING "Could not confirm the SH-4 calling convention. "
                        "Compile Shine, SH4ZAM and their callers with -ml -m4-single-only. "
                        "Apply both flags to C and assembly sources.")
    endif()
endfunction()
if(CMAKE_CROSSCOMPILING)
    shine_check_sh4_abi()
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

# SH4ZAM 0.11.0 comes with and without the combined matrix load.
# Use separate calls if we cannot find its declaration.
get_target_property(shz_source sh4zam SOURCE_DIR)
get_target_property(shz_includes sh4zam INTERFACE_INCLUDE_DIRECTORIES)
set(shz_load_add "")
foreach(dir IN ITEMS "${shz_source}/include" ${shz_includes})
    set(header "${dir}/sh4zam/shz_xmtrx.h")
    if(EXISTS "${header}")
        set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${header}")
        file(STRINGS "${header}" shz_load_add LIMIT_COUNT 1 REGEX "void[ \t]+shz_xmtrx_load_add_4x4")
        break()
    endif()
endforeach()
if(NOT shz_load_add)
    target_compile_definitions(shine_pvr PRIVATE SHINE_SPLIT_MATRIX_LOAD)
endif()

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
        # Move the texture boundary by the smallest permitted increment.
        add_executable(test_hw_dc_arena tests/hw_dc.c src/pvr/hw_dc.c)
        target_link_libraries(test_hw_dc_arena PRIVATE shine::core)
        target_compile_definitions(test_hw_dc_arena PRIVATE SHINE_HW_TEXTURE_BYTES=0x00400100u)
        target_compile_options(test_hw_dc_arena PRIVATE -UNDEBUG -fno-strict-aliasing)
        foreach(test IN ITEMS tiles hw_dc hw_dc_arena stream points stream_clip tick)
            add_test(NAME ${test} COMMAND test_${test})
        endforeach()
        add_test(NAME assets_and_runtime COMMAND "${Python3_EXECUTABLE}"
                 "${CMAKE_CURRENT_SOURCE_DIR}/tests/bake.py"
                 "$<TARGET_FILE:test_world>" "$<TARGET_FILE:test_runtime>")
    endif()
endif()

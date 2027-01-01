cmake_minimum_required(VERSION 3.20)
project(shine VERSION 0.1.0 LANGUAGES C ASM)

# Use the project's sh4zam target if it has one, or else a checkout. Nothing is
# downloaded.
if(NOT TARGET sh4zam)
    set(SH4ZAM "${CMAKE_CURRENT_SOURCE_DIR}/../sh4zam" CACHE PATH "SH4ZAM source directory")
    if(NOT EXISTS "${SH4ZAM}/CMakeLists.txt")
        message(FATAL_ERROR "Set -DSH4ZAM=/path/to/sh4zam or provide a sh4zam target")
    endif()
    add_subdirectory("${SH4ZAM}" sh4zam EXCLUDE_FROM_ALL)
endif()

if(CMAKE_CROSSCOMPILING)
    include(CheckCCompilerFlag)
    set(_shine_prev_try_type "${CMAKE_TRY_COMPILE_TARGET_TYPE}")
    set(CMAKE_TRY_COMPILE_TARGET_TYPE STATIC_LIBRARY)
    check_c_compiler_flag("-mfsca;-mfsrra" SHINE_HAVE_FSCA_FSRRA)
    if(DEFINED _shine_prev_try_type AND NOT _shine_prev_try_type STREQUAL "")
        set(CMAKE_TRY_COMPILE_TARGET_TYPE "${_shine_prev_try_type}")
    else()
        unset(CMAKE_TRY_COMPILE_TARGET_TYPE)
    endif()
endif()

option(SHINE_OCRAM "Place the block workspace in SH-4 operand RAM" OFF)

set(_shine_host_testing FALSE)
if(CMAKE_SOURCE_DIR STREQUAL CMAKE_CURRENT_SOURCE_DIR AND NOT CMAKE_CROSSCOMPILING)
    include(CTest)
    if(BUILD_TESTING)
        set(_shine_host_testing TRUE)
    endif()
endif()

function(shine_layer target)
    add_library(${target} STATIC ${ARGN})
    target_compile_features(${target} PUBLIC c_std_17)
    set_target_properties(${target} PROPERTIES C_EXTENSIONS ON)
    target_include_directories(${target} PUBLIC
        $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
        $<INSTALL_INTERFACE:include>)
    # Keep SH4ZAM and Shine asserts out of cross/library builds, while preserving
    # host precondition asserts in stream.c/points.c under CTest.
    target_compile_definitions(${target} PRIVATE SHZ_SH4_DOT_FIPR)
    if(NOT _shine_host_testing)
        target_compile_definitions(${target} PRIVATE NDEBUG)
    endif()
    target_compile_options(${target} PRIVATE
        $<$<COMPILE_LANGUAGE:C>:-ffast-math;-ffp-contract=fast;-fno-strict-aliasing;-ffunction-sections;-fdata-sections>
        $<$<AND:$<COMPILE_LANGUAGE:C>,$<BOOL:${CMAKE_CROSSCOMPILING}>>:-ffreestanding>
        $<$<AND:$<COMPILE_LANGUAGE:C>,$<BOOL:${_shine_host_testing}>>:-UNDEBUG>
        $<$<AND:$<COMPILE_LANGUAGE:C>,$<NOT:$<CONFIG:Debug,RelWithDebInfo>>>:-O3>)
    if(SHINE_HAVE_FSCA_FSRRA)
        target_compile_options(${target} PRIVATE $<$<COMPILE_LANGUAGE:C>:-mfsca;-mfsrra>)
    endif()
endfunction()

shine_layer(shine_core src/core/actor.c src/core/mesh.c src/core/pipeline.c
    src/core/skin.c src/core/texture.c src/core/view.c
    src/core/volume.c src/core/world.c)
add_library(shine::core ALIAS shine_core)
target_link_libraries(shine_core PUBLIC sh4zam)
if(UNIX AND NOT CMAKE_CROSSCOMPILING)
    target_link_libraries(shine_core PUBLIC m)
endif()

shine_layer(shine_pvr src/pvr/actor.c src/pvr/draw.c src/pvr/frame.c
    src/pvr/hw_dc.c src/pvr/material.c src/pvr/points.c src/pvr/points.S
    src/pvr/pvr.c src/pvr/shadow.c src/pvr/splat.c
    src/pvr/sprites.c src/pvr/stage.c src/pvr/stream.c src/pvr/stream.S
    src/pvr/stream_clip.c src/pvr/tick.c src/pvr/world.c)
add_library(shine::pvr ALIAS shine_pvr)
add_library(shine::shine ALIAS shine_pvr)
target_link_libraries(shine_pvr PUBLIC shine_core)

# Some SH4ZAM 0.11.0 headers lack the combined matrix load.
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

if(_shine_host_testing)
    find_package(Python3 3.9 REQUIRED COMPONENTS Interpreter)
    file(GLOB tests CONFIGURE_DEPENDS tests/*.c)
    foreach(source IN LISTS tests)
        cmake_path(GET source STEM test)
        add_executable(test_${test} "${source}")
        target_link_libraries(test_${test} PRIVATE shine::shine)
        # The test programs use assertions even in Release builds.
        target_compile_options(test_${test} PRIVATE -UNDEBUG -fno-strict-aliasing)
        if(NOT test MATCHES "^(world|runtime)$")
            add_test(NAME ${test} COMMAND test_${test})
        endif()
    endforeach()
    # Test the driver again with the texture area one step larger.
    add_executable(test_hw_dc_arena tests/hw_dc.c src/pvr/hw_dc.c)
    target_link_libraries(test_hw_dc_arena PRIVATE shine::core)
    target_compile_definitions(test_hw_dc_arena PRIVATE SHINE_HW_TEXTURE_BYTES=0x00400100u)
    target_compile_options(test_hw_dc_arena PRIVATE -UNDEBUG -fno-strict-aliasing)
    add_test(NAME hw_dc_arena COMMAND test_hw_dc_arena)
    add_test(NAME assets_and_runtime COMMAND "${Python3_EXECUTABLE}"
             "${CMAKE_CURRENT_SOURCE_DIR}/tests/bake.py"
             "$<TARGET_FILE:test_world>" "$<TARGET_FILE:test_runtime>")
endif()

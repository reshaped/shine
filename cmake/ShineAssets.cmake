# A project with a lower minimum would get a CMP0116 warning for each asset.
cmake_policy(VERSION 3.20)

# Generate one asset. Add the output to a target or ROM disk dependency.
# The .shp palette of a pal4 or pal8 texture is an output too.
# The Xcode and Visual Studio generators need CMake 3.21 for DEPFILE.
function(shine_bake output input)
    find_package(Python3 3.9 REQUIRED COMPONENTS Interpreter)
    cmake_parse_arguments(BAKE "" "INDEX;ATLAS" "OPTIONS;DEPENDS" ${ARGN})
    set(tools "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/../tools")
    file(GLOB modules CONFIGURE_DEPENDS "${tools}/*.py")
    get_filename_component(source "${input}" ABSOLUTE BASE_DIR "${CMAKE_CURRENT_SOURCE_DIR}")
    get_filename_component(dest "${output}" ABSOLUTE BASE_DIR "${CMAKE_CURRENT_BINARY_DIR}")
    set(outputs "${dest}")
    if(BAKE_INDEX)
        get_filename_component(index "${BAKE_INDEX}" ABSOLUTE BASE_DIR "${CMAKE_CURRENT_BINARY_DIR}")
        list(APPEND BAKE_OPTIONS --index "${index}")
        list(APPEND outputs "${index}")
    endif()
    if(BAKE_ATLAS)
        # An atlas is an in-place manifest recorded in DEPFILE; do not list it
        # in OUTPUT or Ninja/Make will report a dependency cycle.
        get_filename_component(atlas "${BAKE_ATLAS}" ABSOLUTE BASE_DIR "${CMAKE_CURRENT_SOURCE_DIR}")
        list(APPEND BAKE_OPTIONS --atlas "${atlas}")
    endif()
    if(BAKE_OPTIONS MATCHES "(^|;)--format[;=]pal[48](;|$)")
        cmake_path(REPLACE_EXTENSION dest LAST_ONLY .shp OUTPUT_VARIABLE palette)
        if(BAKE_OPTIONS MATCHES "(^|;)--palette[;=]([^;]+)")
            get_filename_component(palette "${CMAKE_MATCH_2}" ABSOLUTE BASE_DIR "${CMAKE_CURRENT_BINARY_DIR}")
        endif()
        list(APPEND outputs "${palette}")
    endif()
    # The output's folder may become the ROM disk, so keep the depfile out of it.
    string(SHA1 name "${dest}")
    set(depfile "${CMAKE_CURRENT_BINARY_DIR}/CMakeFiles/shine/${name}.d")
    add_custom_command(OUTPUT ${outputs}
        COMMAND "${Python3_EXECUTABLE}" "${tools}/shine-bake" "${source}" -o "${dest}"
                --depfile "${depfile}" ${BAKE_OPTIONS}
        DEPENDS "${source}" "${tools}/shine-bake" ${modules} ${BAKE_DEPENDS}
        DEPFILE "${depfile}"
        VERBATIM)
endfunction()

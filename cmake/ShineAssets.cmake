# Generate one asset. Add the output to a target or ROM disk dependency.
function(shine_bake output input)
    find_package(Python3 3.9 REQUIRED COMPONENTS Interpreter)
    cmake_parse_arguments(BAKE "" "INDEX" "OPTIONS;DEPENDS" ${ARGN})
    set(tools "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/../tools")
    get_filename_component(source "${input}" ABSOLUTE BASE_DIR "${CMAKE_CURRENT_SOURCE_DIR}")
    get_filename_component(dest "${output}" ABSOLUTE BASE_DIR "${CMAKE_CURRENT_BINARY_DIR}")
    set(outputs "${dest}")
    if(BAKE_INDEX)
        get_filename_component(index "${BAKE_INDEX}" ABSOLUTE BASE_DIR "${CMAKE_CURRENT_BINARY_DIR}")
        list(APPEND BAKE_OPTIONS --index "${index}")
        list(APPEND outputs "${index}")
    endif()
    add_custom_command(OUTPUT ${outputs}
        COMMAND "${Python3_EXECUTABLE}" "${tools}/shine-bake" "${source}" -o "${dest}" ${BAKE_OPTIONS}
        DEPENDS "${source}" "${tools}/shine-bake" "${tools}/mesh.py"
                "${tools}/texture.py" "${tools}/world.py" "${tools}/shnw.py" ${BAKE_DEPENDS}
        VERBATIM)
endfunction()

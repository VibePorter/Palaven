# Replace selected translation units in place in the source list, preserving link order.
find_package(Python3 COMPONENTS Interpreter REQUIRED)
set(_trail_tool "${CMAKE_CURRENT_LIST_DIR}/../../tools/me3/memory_trail.py")
set(_trail_dir "${CMAKE_CURRENT_BINARY_DIR}/me3_trail")
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS
    "${_trail_tool}" "${CMAKE_CURRENT_LIST_DIR}/../../tools/me3/trail_sites.tsv")
execute_process(COMMAND "${Python3_EXECUTABLE}" -IB "${_trail_tool}"
    --gen "${REXGLUE_ENTRYPOINT_INCLUDE_DIR}" --out "${_trail_dir}"
    OUTPUT_VARIABLE _trail_files OUTPUT_STRIP_TRAILING_WHITESPACE COMMAND_ERROR_IS_FATAL ANY)
foreach(_file IN LISTS _trail_files)
    set(_orig "${REXGLUE_ENTRYPOINT_INCLUDE_DIR}/${_file}")
    list(FIND REXGLUE_ENTRYPOINT_GENERATED_SOURCES "${_orig}" _position)
    if(_position LESS 0)
        message(FATAL_ERROR "Missing trail source ${_orig}")
    endif()
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${_orig}")
    list(REMOVE_AT REXGLUE_ENTRYPOINT_GENERATED_SOURCES ${_position})
    list(INSERT REXGLUE_ENTRYPOINT_GENERATED_SOURCES ${_position} "${_trail_dir}/${_file}")
    set_source_files_properties("${_trail_dir}/${_file}" PROPERTIES COMPILE_OPTIONS "${REXGLUE_RECOMP_OPTIONS}")
endforeach()
message(STATUS "ME3 render trail: B55 226 loads, runtime opt-in")

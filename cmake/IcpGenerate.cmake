# icp_generate_cpp(<target> <definition.toml>...)
#
# Generates <name>.icp.hpp from each definition file with tools/icpgen.py at build time
# (again whenever the file or the generator changes) and puts it on the target's include
# path: #include "device.icp.hpp". Needs Python 3.11+ (Python3_EXECUTABLE).

set(ICPGEN_SCRIPT ${CMAKE_CURRENT_LIST_DIR}/../tools/icpgen.py CACHE INTERNAL "")

function(icp_generate_cpp target)
  if(NOT Python3_EXECUTABLE)
    message(FATAL_ERROR "icp_generate_cpp needs Python 3.11+: find_package(Python3 3.11 COMPONENTS Interpreter)")
  endif()
  foreach(definition IN LISTS ARGN)
    get_filename_component(definition ${definition} ABSOLUTE)
    get_filename_component(stem ${definition} NAME_WE)
    set(out_dir ${CMAKE_BINARY_DIR}/icpgen)
    set(header ${out_dir}/${stem}.icp.hpp)
    # One generating target per definition file, shared by every target that uses it.
    set(gen_target icpgen_${stem})
    if(NOT TARGET ${gen_target})
      add_custom_command(
        OUTPUT ${header}
        COMMAND ${Python3_EXECUTABLE} ${ICPGEN_SCRIPT} ${definition} --cpp ${header}
        DEPENDS ${definition} ${ICPGEN_SCRIPT}
        COMMENT "icpgen: ${stem}.icp.hpp from ${stem}.toml"
        VERBATIM)
      add_custom_target(${gen_target} DEPENDS ${header})
    endif()
    add_dependencies(${target} ${gen_target})
    target_include_directories(${target} PRIVATE ${out_dir})
  endforeach()
endfunction()

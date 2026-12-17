# C++ sample: typed method with in/out and out parameters, a struct result, a plain
# function and error handling, through the header-only wrapper icp.hpp. The methods are
# defined once in idl/device.toml; device.icp.hpp is generated at build time.

foreach(name measure_server measure_client)
  add_executable(${name} ${name}.cpp)
  target_link_libraries(${name} PRIVATE icpservice)
  icp_generate_cpp(${name} ${PROJECT_SOURCE_DIR}/idl/device.toml)
  if(MSVC)
    target_compile_options(${name} PRIVATE /W4 /permissive- /utf-8)
  endif()
endforeach()

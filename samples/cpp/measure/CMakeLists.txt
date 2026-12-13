# C++ sample: typed method with in/out and out parameters, a struct result, a plain
# function and error handling, through the header-only wrapper icp.hpp.

foreach(name measure_server measure_client)
  add_executable(${name} ${name}.cpp device_api.hpp)
  target_link_libraries(${name} PRIVATE icpservice)
  if(MSVC)
    target_compile_options(${name} PRIVATE /W4 /permissive- /utf-8)
  endif()
endforeach()

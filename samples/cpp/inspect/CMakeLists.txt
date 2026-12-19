# C++ process D of the Inspect demo (samples/inspect.md): the motion service, plain
# functions and a remote object through icp.hpp.

add_executable(inspect_motion motion.cpp)
target_link_libraries(inspect_motion PRIVATE icpservice)
if(MSVC)
  target_compile_options(inspect_motion PRIVATE /W4 /permissive- /utf-8)
endif()

cmake_minimum_required(VERSION 3.25)
project(EcalEvalCpp CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

# eCAL 6.1 and msgpack come from vcpkg (vcpkg.json next to this file).
# The vcpkg eCAL port is static-only.
find_package(eCAL CONFIG REQUIRED)
find_package(msgpack-cxx CONFIG REQUIRED)

add_executable(ecal_eval_cpp main.cpp)
target_link_libraries(ecal_eval_cpp PRIVATE eCAL::core eCAL::core_c msgpack-cxx)
if(MSVC)
  target_compile_options(ecal_eval_cpp PRIVATE /W4 /utf-8)
endif()

# ecal_core_c.dll for the C# program: eCAL linked statically, C API re-exported (.def file).
file(WRITE ${CMAKE_CURRENT_BINARY_DIR}/ecal_core_c_shim.cpp "// eCAL C API re-exported through ecal_core_c.def\n")
add_library(ecal_core_c_shim SHARED ${CMAKE_CURRENT_BINARY_DIR}/ecal_core_c_shim.cpp ecal_core_c.def)
set_target_properties(ecal_core_c_shim PROPERTIES OUTPUT_NAME ecal_core_c)
target_link_libraries(ecal_core_c_shim PRIVATE eCAL::core_c eCAL::core)

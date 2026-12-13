cmake_minimum_required(VERSION 3.25)
project(EcalEvalCpp CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

# eCAL 6.1 and msgpack come from vcpkg (vcpkg.json next to this file).
find_package(eCAL CONFIG REQUIRED)
find_package(msgpack-cxx CONFIG REQUIRED)

add_executable(ecal_eval_cpp main.cpp)
target_link_libraries(ecal_eval_cpp PRIVATE eCAL::core eCAL::core_c msgpack-cxx)
if(MSVC)
  target_compile_options(ecal_eval_cpp PRIVATE /W4 /utf-8)
endif()

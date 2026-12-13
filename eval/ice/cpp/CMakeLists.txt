cmake_minimum_required(VERSION 3.25)
project(IceEvalCpp CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

# Ice_DIR points at the cmake folder of the ZeroC.Ice.Cpp NuGet package (see run_matrix.ps1).
find_package(Ice 3.8 REQUIRED CONFIG)

add_executable(ice_eval_cpp main.cpp ../Device.ice)
slice2cpp_generate(ice_eval_cpp)
target_link_libraries(ice_eval_cpp PRIVATE Ice::Ice)
if(MSVC)
  target_compile_options(ice_eval_cpp PRIVATE /W4 /utf-8)
endif()

# Copy the Ice DLLs next to the executable. bzip2.dll is not part of TARGET_RUNTIME_DLLS:
# the package lists it separately in the ICE_RUNTIME_DLLS property of Ice::Ice.
add_custom_command(TARGET ice_eval_cpp POST_BUILD
  COMMAND ${CMAKE_COMMAND} -E copy_if_different
          $<TARGET_RUNTIME_DLLS:ice_eval_cpp>
          $<GENEX_EVAL:$<TARGET_PROPERTY:Ice::Ice,ICE_RUNTIME_DLLS>>
          $<TARGET_FILE_DIR:ice_eval_cpp>
  COMMAND_EXPAND_LISTS)

cmake_minimum_required(VERSION 3.25)

project(IcpService VERSION 0.1.0 LANGUAGES C CXX)

# C is used only to check that icpservice.h compiles as plain C.
set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

# All executables and DLLs land in one folder per configuration (build/bin/<Config>),
# so test programs find icpservice.dll without copying.
set(CMAKE_RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/bin)
set(CMAKE_LIBRARY_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/bin)
set(CMAKE_ARCHIVE_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/lib)

option(ICP_BUILD_TESTS "Build and register the native, Python and .NET tests" ON)
option(ICP_BUILD_SAMPLES "Build the samples" ON)
option(ICP_BUILD_BENCH "Build the benchmark program (bench/)" ON)

# The shared library exports only the C functions marked ICP_API (icpservice.h). On Linux
# this also keeps the internal core private: the tests link the core statically as well,
# and exported copies would otherwise replace the library's own (ELF symbol interposition).
set(CMAKE_CXX_VISIBILITY_PRESET hidden)
set(CMAKE_C_VISIBILITY_PRESET hidden)
set(CMAKE_VISIBILITY_INLINES_HIDDEN ON)

# Sanitizers (GCC/Clang), e.g. -DICP_SANITIZE=address,undefined: preset linux-asan.
set(ICP_SANITIZE "" CACHE STRING "Sanitizers for GCC/Clang builds, e.g. address,undefined")
if(ICP_SANITIZE AND NOT MSVC)
  add_compile_options(-fsanitize=${ICP_SANITIZE} -fno-omit-frame-pointer -fno-sanitize-recover=all)
  add_link_options(-fsanitize=${ICP_SANITIZE})
endif()

# Warnings for our own targets (not for dependencies).
function(icp_warnings target)
  if(MSVC)
    target_compile_options(${target} PRIVATE /W4 /utf-8 $<$<COMPILE_LANGUAGE:CXX>:/permissive->)
  else()
    target_compile_options(${target} PRIVATE -Wall -Wextra -Wpedantic)
  endif()
endfunction()

# Python 3.11+ runs the code generator (tools/icpgen.py) and the Python tests.
find_package(Python3 3.11 COMPONENTS Interpreter)
include(cmake/IcpGenerate.cmake)

find_package(asio CONFIG REQUIRED)
find_package(msgpack-cxx CONFIG REQUIRED)
find_package(Threads REQUIRED)

# Settings shared by every target that uses Asio (on Windows: Windows 10 or later).
set(ICP_ASIO_DEFINITIONS ASIO_STANDALONE ASIO_NO_DEPRECATED)
if(WIN32)
  list(APPEND ICP_ASIO_DEFINITIONS _WIN32_WINNT=0x0A00)
endif()

# ---- internal core (static) --------------------------------------------------
# Everything except the exported C functions. Linked into the DLL and into the unit
# tests, which test internal parts (framing, transport) directly.
add_library(icp_core STATIC
  native/src/protocol/frame.cpp
  native/src/transport/endpoint.cpp
  native/src/transport/io_runtime.cpp
  native/src/transport/server.cpp
  native/src/transport/client.cpp
  native/src/transport/pipe.cpp
  native/src/rpc/signature.cpp
  native/src/rpc/msgpack_scan.cpp
  native/src/rpc/worker_pool.cpp
  native/src/rpc/server.cpp
  native/src/rpc/connection_pool.cpp
)
target_include_directories(icp_core PUBLIC
  ${CMAKE_CURRENT_SOURCE_DIR}/native/src
  ${CMAKE_CURRENT_SOURCE_DIR}/native/include
)
target_compile_definitions(icp_core PUBLIC ${ICP_ASIO_DEFINITIONS})
target_link_libraries(icp_core PUBLIC asio::asio msgpack-cxx Threads::Threads)
set_target_properties(icp_core PROPERTIES POSITION_INDEPENDENT_CODE ON)
icp_warnings(icp_core)

# ---- native DLL ------------------------------------------------------------
add_library(icpservice SHARED
  native/src/c_api.cpp
)
target_include_directories(icpservice PUBLIC
  $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/native/include>
)
target_compile_definitions(icpservice PRIVATE
  ICP_BUILD ICP_VERSION_STRING="${PROJECT_VERSION}" ${ICP_ASIO_DEFINITIONS}
)
target_link_libraries(icpservice PRIVATE icp_core)
# icp.hpp, the header-only C++ wrapper, packs values with msgpack-cxx (header-only).
target_link_libraries(icpservice INTERFACE msgpack-cxx)
icp_warnings(icpservice)
if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
  target_link_options(icpservice PRIVATE LINKER:--no-undefined)   # fail at link time, not load time
endif()

# ---- samples ---------------------------------------------------------------
if(ICP_BUILD_SAMPLES)
  if(Python3_FOUND)
    add_subdirectory(samples/cpp/measure)
  else()
    message(WARNING "Python 3.11+ not found: the samples (generated from idl/) are skipped")
  endif()
endif()

# ---- benchmark -------------------------------------------------------------
# C++ side of bench/run_bench.ps1 (M0 harness test case).
if(ICP_BUILD_BENCH)
  add_executable(icp_bench bench/cpp/icp_bench.cpp)
  target_link_libraries(icp_bench PRIVATE icpservice)
  icp_warnings(icp_bench)
endif()

# ---- tests -----------------------------------------------------------------
if(ICP_BUILD_TESTS)
  enable_testing()
  add_subdirectory(tests/native)

  # Python binding test (ctypes): loads the freshly built DLL.
  if(Python3_FOUND)
    # Code generator: definition parsing, errors, and the generated Python code.
    add_test(NAME tools.icpgen
      COMMAND ${Python3_EXECUTABLE} -I -m unittest discover -s tests/tools -t tests/tools -v
      WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR})
    set_tests_properties(tools.icpgen PROPERTIES ENVIRONMENT "ICPSERVICE_DLL=$<TARGET_FILE:icpservice>")
    add_test(NAME python.binding
      COMMAND ${Python3_EXECUTABLE} -I -m unittest discover -s tests -t . -v
      WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}/python)
    set_tests_properties(python.binding PROPERTIES ENVIRONMENT
      "ICPSERVICE_DLL=$<TARGET_FILE:icpservice>;ICP_EXPECTED_VERSION=${PROJECT_VERSION}")
    # C++ sample run end to end: server and client in two processes.
    if(ICP_BUILD_SAMPLES)
      add_test(NAME sample.cpp.measure
        COMMAND ${Python3_EXECUTABLE} -I ${CMAKE_CURRENT_SOURCE_DIR}/samples/cpp/measure/run_demo.py
                $<TARGET_FILE:measure_server> $<TARGET_FILE:measure_client>)
      set_tests_properties(sample.cpp.measure PROPERTIES TIMEOUT 120)
      if(WIN32)
        add_test(NAME sample.cpp.measure.pipe
          COMMAND ${Python3_EXECUTABLE} -I ${CMAKE_CURRENT_SOURCE_DIR}/samples/cpp/measure/run_demo.py
                  $<TARGET_FILE:measure_server> $<TARGET_FILE:measure_client> pipe://IcpService.Sample.Measure)
        set_tests_properties(sample.cpp.measure.pipe PROPERTIES TIMEOUT 120)
      endif()
    endif()
  else()
    message(WARNING "Python 3.11+ not found: Python tests are skipped")
  endif()

  # .NET binding test (P/Invoke): xUnit project, loads the freshly built DLL.
  find_program(DOTNET_EXECUTABLE dotnet)
  if(DOTNET_EXECUTABLE)
    add_test(NAME dotnet.binding
      COMMAND ${DOTNET_EXECUTABLE} test ${CMAKE_CURRENT_SOURCE_DIR}/dotnet/IcpService.Net.Tests
              -c $<CONFIG> --nologo)
    set_tests_properties(dotnet.binding PROPERTIES ENVIRONMENT
      "ICPSERVICE_DLL=$<TARGET_FILE:icpservice>;ICP_EXPECTED_VERSION=${PROJECT_VERSION}")
  else()
    message(WARNING "dotnet not found: .NET tests are skipped")
  endif()
endif()

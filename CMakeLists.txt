cmake_minimum_required(VERSION 3.25)

project(IcpService VERSION 1.0.0 LANGUAGES C CXX)

# The version the library reports (icp_version): PROJECT_VERSION plus a pre-release suffix
# ("-rc.1" for a release candidate, empty for a release).
# 1.0.0: the C API is stable; within 1.x functions are only appended.
set(ICP_VERSION_SUFFIX "")
set(ICP_VERSION "${PROJECT_VERSION}${ICP_VERSION_SUFFIX}")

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
find_package(OpenSSL 3 REQUIRED)   # tls:// (Phase 5); static, see cmake/triplets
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
  native/src/transport/log.cpp
  native/src/transport/tls.cpp
  native/src/transport/io_runtime.cpp
  native/src/transport/server.cpp
  native/src/transport/client.cpp
  native/src/transport/pipe.cpp
  native/src/rpc/signature.cpp
  native/src/rpc/msgpack_scan.cpp
  native/src/rpc/worker_pool.cpp
  native/src/rpc/server.cpp
  native/src/rpc/connection_pool.cpp
  native/src/rpc/call_context.cpp
  native/src/rpc/objects.cpp
  native/src/rpc/subscriptions.cpp
)
target_include_directories(icp_core PUBLIC
  ${CMAKE_CURRENT_SOURCE_DIR}/native/src
  ${CMAKE_CURRENT_SOURCE_DIR}/native/include
)
target_compile_definitions(icp_core PUBLIC ${ICP_ASIO_DEFINITIONS})
target_link_libraries(icp_core PUBLIC asio::asio msgpack-cxx Threads::Threads OpenSSL::SSL OpenSSL::Crypto)
set_target_properties(icp_core PROPERTIES POSITION_INDEPENDENT_CODE ON)
icp_warnings(icp_core)

# ---- native DLL ------------------------------------------------------------
add_library(icpservice SHARED
  native/src/c_api.cpp
)
target_include_directories(icpservice PUBLIC
  $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/native/include>
  $<INSTALL_INTERFACE:include>
)
target_compile_definitions(icpservice PRIVATE
  ICP_BUILD ICP_VERSION_STRING="${ICP_VERSION}" ${ICP_ASIO_DEFINITIONS}
)
target_link_libraries(icpservice PRIVATE icp_core)
if(UNIX)
  # OpenSSL is linked in statically: keep its symbols out of the library's exports, and bind
  # the library's own calls to its own copy, so a process that also loads the system's
  # libssl (Python's ssl module, for one) never mixes the two.
  target_link_options(icpservice PRIVATE "LINKER:--exclude-libs,ALL" "LINKER:-Bsymbolic")
endif()
# icp.hpp, the header-only C++ wrapper, packs values with msgpack-cxx (header-only). The
# installed package carries msgpack-cxx's headers in its include folder, with its settings.
target_link_libraries(icpservice INTERFACE $<BUILD_INTERFACE:msgpack-cxx>)
target_compile_definitions(icpservice INTERFACE
  $<INSTALL_INTERFACE:MSGPACK_NO_BOOST> $<INSTALL_INTERFACE:MSGPACK_DEFAULT_API_VERSION=3>
)
target_compile_features(icpservice INTERFACE cxx_std_20)
icp_warnings(icpservice)
if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
  target_link_options(icpservice PRIVATE LINKER:--no-undefined)   # fail at link time, not load time
endif()

# ---- install and the C++ package (Phase 4, task 3) ----------------------------
# cmake --install <build> --config Release --prefix <dir>, or cpack: a ZIP (Windows) or
# .tar.gz (Linux) with the library, icpservice.h, icp.hpp, msgpack-cxx's headers and a
# CMake package config: find_package(IcpService CONFIG) gives IcpService::icpservice.
include(CMakePackageConfigHelpers)
install(TARGETS icpservice EXPORT IcpServiceTargets
  RUNTIME DESTINATION bin
  LIBRARY DESTINATION lib
  ARCHIVE DESTINATION lib
)
install(FILES native/include/icpservice.h native/include/icp.hpp DESTINATION include)
get_target_property(ICP_MSGPACK_INCLUDE msgpack-cxx INTERFACE_INCLUDE_DIRECTORIES)
list(GET ICP_MSGPACK_INCLUDE 0 ICP_MSGPACK_INCLUDE)
install(FILES ${ICP_MSGPACK_INCLUDE}/msgpack.hpp DESTINATION include)
install(DIRECTORY ${ICP_MSGPACK_INCLUDE}/msgpack DESTINATION include)
if(EXISTS ${ICP_MSGPACK_INCLUDE}/../share/msgpack/copyright)
  install(FILES ${ICP_MSGPACK_INCLUDE}/../share/msgpack/copyright
          DESTINATION share/doc/IcpService RENAME msgpack-cxx-LICENSE.txt)
endif()
install(FILES README.md DESTINATION share/doc/IcpService)
install(EXPORT IcpServiceTargets NAMESPACE IcpService:: DESTINATION lib/cmake/IcpService)
configure_package_config_file(cmake/IcpServiceConfig.cmake.in
  ${CMAKE_BINARY_DIR}/IcpServiceConfig.cmake INSTALL_DESTINATION lib/cmake/IcpService)
# 1.x versions only append to the C API: any 1.x package satisfies find_package(IcpService 1.0).
write_basic_package_version_file(${CMAKE_BINARY_DIR}/IcpServiceConfigVersion.cmake
  VERSION ${PROJECT_VERSION} COMPATIBILITY SameMajorVersion)
install(FILES ${CMAKE_BINARY_DIR}/IcpServiceConfig.cmake ${CMAKE_BINARY_DIR}/IcpServiceConfigVersion.cmake
        DESTINATION lib/cmake/IcpService)

if(WIN32)
  set(CPACK_GENERATOR ZIP)
  set(ICP_PACKAGE_RID win-x64)
else()
  set(CPACK_GENERATOR TGZ)
  set(ICP_PACKAGE_RID linux-x64)
endif()
set(CPACK_PACKAGE_NAME IcpService)
set(CPACK_PACKAGE_VERSION ${ICP_VERSION})
set(CPACK_PACKAGE_FILE_NAME IcpService-${ICP_VERSION}-${ICP_PACKAGE_RID})
set(CPACK_INCLUDE_TOPLEVEL_DIRECTORY ON)
set(CPACK_OUTPUT_FILE_PREFIX ${CMAKE_BINARY_DIR}/packages)
include(CPack)

# ---- samples ---------------------------------------------------------------
if(ICP_BUILD_SAMPLES)
  add_subdirectory(samples/cpp/inspect)   # process D of the Inspect demo (no generated code)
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
  # Test certificates for tls:// (Phase 5): made once per test run by tools/icpcert.py, which
  # needs the Python package 'cryptography'. Without it the TLS tests skip.
  set(ICP_TEST_PKI "${CMAKE_BINARY_DIR}/test-pki")
  set(ICP_HAVE_CRYPTOGRAPHY OFF)
  if(Python3_FOUND)
    execute_process(COMMAND ${Python3_EXECUTABLE} -I -c "import cryptography"
                    RESULT_VARIABLE icp_crypto_rc OUTPUT_QUIET ERROR_QUIET)
    if(icp_crypto_rc EQUAL 0)
      set(ICP_HAVE_CRYPTOGRAPHY ON)
      add_test(NAME tls.pki
        COMMAND ${Python3_EXECUTABLE} -I tools/icpcert.py test-pki "${ICP_TEST_PKI}"
        WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR})
      set_tests_properties(tls.pki PROPERTIES FIXTURES_SETUP test_pki)
    else()
      message(STATUS "Python package 'cryptography' not found: the TLS tests will skip")
    endif()
  endif()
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
    set_tests_properties(python.binding PROPERTIES FIXTURES_REQUIRED test_pki ENVIRONMENT
      "ICPSERVICE_DLL=$<TARGET_FILE:icpservice>;ICP_EXPECTED_VERSION=${ICP_VERSION};ICP_TEST_PKI=${ICP_TEST_PKI}")
    # The committed Python sample code must match its definition file.
    add_test(NAME tools.icpgen.samples
      COMMAND ${Python3_EXECUTABLE} -I tools/icpgen.py idl/device.toml
              --python samples/python/measure/device_icp.py --check
      WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR})
  else()
    message(WARNING "Python 3.11+ not found: Python tests are skipped")
  endif()

  # .NET binding test (P/Invoke): xUnit project, loads the freshly built DLL.
  find_program(DOTNET_EXECUTABLE dotnet)
  if(DOTNET_EXECUTABLE)
    add_test(NAME dotnet.binding
      COMMAND ${DOTNET_EXECUTABLE} test ${CMAKE_CURRENT_SOURCE_DIR}/dotnet/IcpService.Net.Tests
              -c $<CONFIG> --nologo)
    set_tests_properties(dotnet.binding PROPERTIES FIXTURES_REQUIRED test_pki ENVIRONMENT
      "ICPSERVICE_DLL=$<TARGET_FILE:icpservice>;ICP_EXPECTED_VERSION=${ICP_VERSION};ICP_TEST_PKI=${ICP_TEST_PKI}")
  else()
    message(WARNING "dotnet not found: .NET tests are skipped")
  endif()

  # User guide (Phase 4, task 4): its examples run as tests, and the guide must show their
  # code as it is (tools/doc_examples.py), with every C function in the C API reference.
  add_executable(guide_examples_cpp docs/examples/cpp/guide.cpp)
  target_link_libraries(guide_examples_cpp PRIVATE icpservice)
  icp_warnings(guide_examples_cpp)
  add_test(NAME docs.examples.cpp COMMAND guide_examples_cpp)
  if(Python3_FOUND)
    add_test(NAME docs.check
      COMMAND ${Python3_EXECUTABLE} -I tools/doc_examples.py --check
      WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR})
    add_test(NAME docs.examples.python
      COMMAND ${Python3_EXECUTABLE} docs/examples/python/guide.py
      WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR})
    set_tests_properties(docs.examples.python PROPERTIES ENVIRONMENT
      "ICPSERVICE_DLL=$<TARGET_FILE:icpservice>;PYTHONPATH=${CMAKE_CURRENT_SOURCE_DIR}/python")
  endif()
  if(DOTNET_EXECUTABLE)
    add_test(NAME docs.examples.dotnet
      COMMAND ${DOTNET_EXECUTABLE} run --project ${CMAKE_CURRENT_SOURCE_DIR}/docs/examples/dotnet -c $<CONFIG>)
    set_tests_properties(docs.examples.dotnet PROPERTIES ENVIRONMENT "ICPSERVICE_DLL=$<TARGET_FILE:icpservice>")
  endif()

  # Language matrix (Phase 2 exit criterion): every sample server called by every sample
  # client, each pair in two processes: interop.<server>.<client>, and over named pipes
  # on Windows as interop.<server>.<client>.pipe.
  if(Python3_FOUND AND ICP_BUILD_SAMPLES)
    set(icp_sample_cpp_server $<TARGET_FILE:measure_server>)
    set(icp_sample_cpp_client $<TARGET_FILE:measure_client>)
    set(icp_sample_languages cpp)
    if(DOTNET_EXECUTABLE)
      # The C# sample is built by a fixture test, as the .NET tests are.
      set(dotnet_sample ${CMAKE_CURRENT_SOURCE_DIR}/samples/dotnet/measure)
      add_test(NAME dotnet.sample.build
        COMMAND ${DOTNET_EXECUTABLE} build ${dotnet_sample} -c $<CONFIG> --nologo -v q)
      set_tests_properties(dotnet.sample.build PROPERTIES FIXTURES_SETUP dotnet_sample)
      set(icp_sample_dotnet_server ${DOTNET_EXECUTABLE} ${dotnet_sample}/bin/$<CONFIG>/net10.0/MeasureSample.dll server)
      set(icp_sample_dotnet_client ${DOTNET_EXECUTABLE} ${dotnet_sample}/bin/$<CONFIG>/net10.0/MeasureSample.dll client)
      list(APPEND icp_sample_languages dotnet)
    endif()
    set(py_sample ${CMAKE_CURRENT_SOURCE_DIR}/samples/python/measure/measure.py)
    set(icp_sample_python_server ${Python3_EXECUTABLE} ${py_sample} server)
    set(icp_sample_python_client ${Python3_EXECUTABLE} ${py_sample} client)
    list(APPEND icp_sample_languages python)

    set(transports tcp)
    if(WIN32)
      list(APPEND transports pipe)
    endif()
    foreach(server IN LISTS icp_sample_languages)
      foreach(client IN LISTS icp_sample_languages)
        foreach(transport IN LISTS transports)
          set(name interop.${server}.${client})
          set(endpoint tcp://127.0.0.1:0)
          if(transport STREQUAL "pipe")
            set(name ${name}.pipe)
            set(endpoint pipe://IcpService.Interop.${server}.${client})
          endif()
          add_test(NAME ${name}
            COMMAND ${Python3_EXECUTABLE} -I ${CMAKE_CURRENT_SOURCE_DIR}/samples/run_pair.py --endpoint ${endpoint}
                    --server ${icp_sample_${server}_server} --client ${icp_sample_${client}_client} --bench 50)
          set_tests_properties(${name} PROPERTIES TIMEOUT 180 ENVIRONMENT
            "ICPSERVICE_DLL=$<TARGET_FILE:icpservice>;PYTHONPATH=${CMAKE_CURRENT_SOURCE_DIR}/python")
          if(server STREQUAL "dotnet" OR client STREQUAL "dotnet")
            set_tests_properties(${name} PROPERTIES FIXTURES_REQUIRED dotnet_sample)
          endif()
        endforeach()
      endforeach()
    endforeach()

    # The Inspect demo (Phase 3, task 7; samples/inspect.md): A (C# UI) -> B (C# service) ->
    # C (Python AI) -> D (C++ motion), with a scenario per feature of call chaining.
    if(DOTNET_EXECUTABLE)
      set(inspect_sample ${CMAKE_CURRENT_SOURCE_DIR}/samples/dotnet/inspect)
      set(inspect_dll ${inspect_sample}/bin/$<CONFIG>/net10.0/InspectSample.dll)
      add_test(NAME dotnet.inspect.build
        COMMAND ${DOTNET_EXECUTABLE} build ${inspect_sample} -c $<CONFIG> --nologo -v q)
      set_tests_properties(dotnet.inspect.build PROPERTIES FIXTURES_SETUP inspect_sample)
      add_test(NAME demo.inspect
        COMMAND ${Python3_EXECUTABLE} -I ${CMAKE_CURRENT_SOURCE_DIR}/samples/run_inspect.py
                --motion $<TARGET_FILE:inspect_motion>
                --ai ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/samples/python/inspect/ai.py
                --service ${DOTNET_EXECUTABLE} ${inspect_dll} service
                --ui ${DOTNET_EXECUTABLE} ${inspect_dll} ui --bench 100)
      set_tests_properties(demo.inspect PROPERTIES TIMEOUT 300 FIXTURES_REQUIRED inspect_sample ENVIRONMENT
        "ICPSERVICE_DLL=$<TARGET_FILE:icpservice>;PYTHONPATH=${CMAKE_CURRENT_SOURCE_DIR}/python;PYTHONIOENCODING=utf-8")
    endif()
  endif()
endif()

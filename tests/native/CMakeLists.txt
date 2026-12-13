find_package(GTest CONFIG REQUIRED)

add_executable(icp_native_tests
  test_version.cpp
  test_dependencies.cpp
  test_c_api.cpp
  test_frame.cpp
  test_transport.cpp
  test_pipe.cpp
  test_signature.cpp
  test_rpc.cpp
  test_pool.cpp
  test_overload.cpp
  test_oneline.cpp
  test_header_c.c
  crash_handler_win.cpp
)
target_link_libraries(icp_native_tests PRIVATE
  icpservice icp_core GTest::gtest_main
)
if(MSVC)
  target_compile_options(icp_native_tests PRIVATE /W4 /utf-8 $<$<COMPILE_LANGUAGE:CXX>:/permissive->)
endif()
target_compile_definitions(icp_native_tests PRIVATE
  ICP_EXPECTED_VERSION="${PROJECT_VERSION}" ${ICP_ASIO_DEFINITIONS}
)

include(GoogleTest)
gtest_discover_tests(icp_native_tests DISCOVERY_MODE PRE_TEST)

# icp_shutdown is once per process: its tests live in their own program, and ctest
# runs each test in a separate process.
add_executable(icp_shutdown_tests test_shutdown.cpp crash_handler_win.cpp)
target_link_libraries(icp_shutdown_tests PRIVATE icpservice GTest::gtest_main)
if(MSVC)
  target_compile_options(icp_shutdown_tests PRIVATE /W4 /utf-8 /permissive-)
endif()
gtest_discover_tests(icp_shutdown_tests DISCOVERY_MODE PRE_TEST)

# The C++ wrapper icp.hpp, used like an application uses it: public headers and the
# DLL only. Its own program, because it starts the process-wide default server.
add_executable(icp_wrapper_tests test_wrapper.cpp crash_handler_win.cpp)
target_link_libraries(icp_wrapper_tests PRIVATE icpservice GTest::gtest_main)
if(MSVC)
  target_compile_options(icp_wrapper_tests PRIVATE /W4 /utf-8 /permissive-)
endif()
gtest_discover_tests(icp_wrapper_tests DISCOVERY_MODE PRE_TEST)

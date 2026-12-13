find_package(GTest CONFIG REQUIRED)

add_executable(icp_native_tests
  test_version.cpp
  test_dependencies.cpp
  test_c_api.cpp
  test_frame.cpp
  test_transport.cpp
  test_signature.cpp
  test_rpc.cpp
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

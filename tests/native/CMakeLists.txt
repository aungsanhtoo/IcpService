find_package(GTest CONFIG REQUIRED)

add_executable(icp_native_tests
  test_version.cpp
  test_dependencies.cpp
)
target_link_libraries(icp_native_tests PRIVATE
  icpservice asio::asio msgpack-cxx GTest::gtest_main
)
if(MSVC)
  target_compile_options(icp_native_tests PRIVATE /W4 /permissive- /utf-8)
endif()
target_compile_definitions(icp_native_tests PRIVATE
  ICP_EXPECTED_VERSION="${PROJECT_VERSION}" ${ICP_ASIO_DEFINITIONS}
)

include(GoogleTest)
gtest_discover_tests(icp_native_tests DISCOVERY_MODE PRE_TEST)

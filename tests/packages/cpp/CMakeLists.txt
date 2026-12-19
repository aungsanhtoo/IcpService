# Builds against the installed C++ package only: -DCMAKE_PREFIX_PATH=<unpacked package>.
cmake_minimum_required(VERSION 3.25)
project(IcpPackageCheck LANGUAGES CXX)

find_package(IcpService 1.0 CONFIG REQUIRED)

add_executable(package_check main.cpp)
target_link_libraries(package_check PRIVATE IcpService::icpservice)
if(WIN32)   # the DLL next to the program
  add_custom_command(TARGET package_check POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy_if_different $<TARGET_FILE:IcpService::icpservice> $<TARGET_FILE_DIR:package_check>)
endif()

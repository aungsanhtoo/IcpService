cmake_minimum_required(VERSION 3.25)
project(GrpcEvalCpp CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

# gRPC and protobuf come from vcpkg (vcpkg.json next to this file).
find_package(protobuf CONFIG REQUIRED)
find_package(gRPC CONFIG REQUIRED)

set(PROTO_DIR ${CMAKE_CURRENT_SOURCE_DIR}/..)
add_executable(grpc_eval_cpp main.cpp ${PROTO_DIR}/device.proto)
target_link_libraries(grpc_eval_cpp PRIVATE gRPC::grpc++ protobuf::libprotobuf)
target_include_directories(grpc_eval_cpp PRIVATE ${CMAKE_CURRENT_BINARY_DIR})

# Generate device.pb.* and device.grpc.pb.* into the build directory.
protobuf_generate(TARGET grpc_eval_cpp LANGUAGE cpp
                  IMPORT_DIRS ${PROTO_DIR} PROTOC_OUT_DIR ${CMAKE_CURRENT_BINARY_DIR})
protobuf_generate(TARGET grpc_eval_cpp LANGUAGE grpc
                  GENERATE_EXTENSIONS .grpc.pb.h .grpc.pb.cc
                  PLUGIN "protoc-gen-grpc=\$<TARGET_FILE:gRPC::grpc_cpp_plugin>"
                  IMPORT_DIRS ${PROTO_DIR} PROTOC_OUT_DIR ${CMAKE_CURRENT_BINARY_DIR})

if(MSVC)
  target_compile_options(grpc_eval_cpp PRIVATE /utf-8)
endif()

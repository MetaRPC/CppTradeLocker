cmake_minimum_required(VERSION 3.24)
project(metarpc_cpptradelocker VERSION 0.1.0 LANGUAGES CXX)

# Tests and examples are built only when this is the main project, not when you add it to yours.
set(CPPTRADELOCKER_IS_MAIN OFF)
if (CMAKE_SOURCE_DIR STREQUAL CMAKE_CURRENT_SOURCE_DIR)
    set(CPPTRADELOCKER_IS_MAIN ON)
    if (NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
        set(CMAKE_BUILD_TYPE Release CACHE STRING "Build type" FORCE)
    endif()
endif()
option(CPPTRADELOCKER_BUILD_TESTS "Build the offline tests" ${CPPTRADELOCKER_IS_MAIN})
option(CPPTRADELOCKER_BUILD_EXAMPLES "Build the examples" ${CPPTRADELOCKER_IS_MAIN})
option(METARPC_USE_PKG_CONFIG "Find gRPC and protobuf with pkg-config only" OFF)

# ---------------------------------------------------------------- gRPC and protobuf
# First their CMake packages, then pkg-config (Debian and Ubuntu do not ship every CMake package).

set(CMAKE_FIND_PACKAGE_TARGETS_GLOBAL ON)  # a project that adds this one must see the targets too
find_package(Threads REQUIRED)
if (NOT METARPC_USE_PKG_CONFIG)
    find_package(Protobuf CONFIG QUIET)
    if (Protobuf_FOUND)
        find_package(gRPC CONFIG QUIET)
    endif()
endif()
if (TARGET gRPC::grpc++ AND TARGET protobuf::libprotobuf)
    set(CPPTRADELOCKER_LIBS gRPC::grpc++ protobuf::libprotobuf)
else()
    find_package(PkgConfig REQUIRED)
    pkg_check_modules(METARPC_GRPCPP REQUIRED IMPORTED_TARGET GLOBAL grpc++)
    pkg_check_modules(METARPC_PROTOBUF REQUIRED IMPORTED_TARGET GLOBAL protobuf)
    set(CPPTRADELOCKER_LIBS PkgConfig::METARPC_GRPCPP PkgConfig::METARPC_PROTOBUF)
endif()

if (TARGET protobuf::protoc AND NOT METARPC_USE_PKG_CONFIG)
    set(CPPTRADELOCKER_PROTOC $<TARGET_FILE:protobuf::protoc>)
else()
    find_program(METARPC_PROTOC protoc REQUIRED)
    set(CPPTRADELOCKER_PROTOC ${METARPC_PROTOC})
endif()
if (TARGET gRPC::grpc_cpp_plugin AND NOT METARPC_USE_PKG_CONFIG)
    set(CPPTRADELOCKER_PLUGIN $<TARGET_FILE:gRPC::grpc_cpp_plugin>)
else()
    find_program(METARPC_GRPC_CPP_PLUGIN grpc_cpp_plugin REQUIRED)
    set(CPPTRADELOCKER_PLUGIN ${METARPC_GRPC_CPP_PLUGIN})
endif()

# ---------------------------------------------------------------- stubs
# Generated at build time by your own protoc. Generated C++ works with one protobuf version only, so it is not in this repository.

set(CPPTRADELOCKER_PROTO_DIR ${CMAKE_CURRENT_SOURCE_DIR}/proto)
set(CPPTRADELOCKER_GEN_DIR ${CMAKE_CURRENT_BINARY_DIR}/generated)
file(MAKE_DIRECTORY ${CPPTRADELOCKER_GEN_DIR})
set(CPPTRADELOCKER_STUBS
    ${CPPTRADELOCKER_GEN_DIR}/tradelocker.pb.cc ${CPPTRADELOCKER_GEN_DIR}/tradelocker.pb.h
    ${CPPTRADELOCKER_GEN_DIR}/tradelocker.grpc.pb.cc ${CPPTRADELOCKER_GEN_DIR}/tradelocker.grpc.pb.h)
add_custom_command(
    OUTPUT ${CPPTRADELOCKER_STUBS}
    COMMAND ${CPPTRADELOCKER_PROTOC} -I ${CPPTRADELOCKER_PROTO_DIR} --cpp_out=${CPPTRADELOCKER_GEN_DIR} --grpc_out=${CPPTRADELOCKER_GEN_DIR}
            --plugin=protoc-gen-grpc=${CPPTRADELOCKER_PLUGIN} tradelocker.proto
    DEPENDS ${CPPTRADELOCKER_PROTO_DIR}/tradelocker.proto
    COMMENT "Generating the TradeLocker gRPC stubs"
    VERBATIM)

# ---------------------------------------------------------------- library

add_library(metarpc_cpptradelocker STATIC
    src/tradelocker_common.cpp
    src/tradelocker_account.cpp   # low layer
    src/tradelocker_service.cpp   # middle layer
    src/tradelocker_sugar.cpp     # top layer
    ${CPPTRADELOCKER_STUBS})
add_library(metarpc::cpptradelocker ALIAS metarpc_cpptradelocker)
target_compile_features(metarpc_cpptradelocker PUBLIC cxx_std_17)
target_include_directories(metarpc_cpptradelocker
    PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/include ${CPPTRADELOCKER_GEN_DIR}
    PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(metarpc_cpptradelocker PUBLIC ${CPPTRADELOCKER_LIBS} Threads::Threads)
if (NOT MSVC)
    target_compile_options(metarpc_cpptradelocker PRIVATE -Wall -Wextra -Wno-unused-parameter)
    set_source_files_properties(${CPPTRADELOCKER_GEN_DIR}/tradelocker.pb.cc ${CPPTRADELOCKER_GEN_DIR}/tradelocker.grpc.pb.cc PROPERTIES COMPILE_OPTIONS "-w")
endif()

# ---------------------------------------------------------------- examples

if (CPPTRADELOCKER_BUILD_EXAMPLES)
    foreach(example quickstart streaming trading low_level)
        add_executable(${example} examples/${example}.cpp)
        target_link_libraries(${example} PRIVATE metarpc_cpptradelocker)
    endforeach()
endif()

# ---------------------------------------------------------------- tests: a fake service in the test process, nothing leaves this machine

if (CPPTRADELOCKER_BUILD_TESTS)
    enable_testing()
    add_executable(test_tradelocker
        tests/test_tradelocker.cpp tests/test_wire.cpp tests/test_examples.cpp
        examples/quickstart.cpp examples/streaming.cpp examples/trading.cpp examples/low_level.cpp)
    target_compile_definitions(test_tradelocker PRIVATE METARPC_EXAMPLES_NO_MAIN)
    target_include_directories(test_tradelocker PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/examples)
    target_link_libraries(test_tradelocker PRIVATE metarpc_cpptradelocker)
    if (WIN32)
        target_link_libraries(test_tradelocker PRIVATE ws2_32)
    endif()
    if (NOT MSVC)
        target_compile_options(test_tradelocker PRIVATE -Wall -Wextra -Wno-unused-parameter)
    endif()
    add_test(NAME tradelocker COMMAND test_tradelocker)
    set_tests_properties(tradelocker PROPERTIES TIMEOUT 900)

    add_executable(test_globals tests/test_globals.cpp)  # what happens at the end of a program needs a program of its own
    target_link_libraries(test_globals PRIVATE metarpc_cpptradelocker)
    add_test(NAME globals COMMAND test_globals)
    set_tests_properties(globals PROPERTIES TIMEOUT 120)
endif()

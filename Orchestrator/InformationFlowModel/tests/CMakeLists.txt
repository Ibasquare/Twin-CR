#
# Copyright (c) 2026, RTE (https://www.rte-france.com)
# See AUTHORS.md
# SPDX-License-Identifier: MPL-2.0
# This file is part of Twin-CR, a platform for real-time cyber-physical
# co-simulation of power systems.
#

# Standalone unit tests for the stochastic building blocks of the Information Flow Model (issue #88).
#
# They do not need the orchestrator (no NATS, ZMQ, ClickHouse, Dynawo): only header-only dependencies are fetched.
#
#   cmake -S Orchestrator/InformationFlowModel/tests -B build-ifm-tests -G Ninja
#   cmake --build build-ifm-tests && ctest --test-dir build-ifm-tests --output-on-failure
cmake_minimum_required(VERSION 3.24)
project(ifm_tests CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS} -O2 -Wall -Wextra -pedantic")

include(FetchContent)
if(POLICY CMP0169)
    cmake_policy(SET CMP0169 OLD)  # graaf is header-only: populate without running its CMakeLists
endif()

# Same pins as Orchestrator/deps/CMakeLists.txt
FetchContent_Declare(json URL https://github.com/nlohmann/json/releases/download/v3.11.3/json.tar.xz)
FetchContent_Declare(
    graaflib
    GIT_REPOSITORY https://github.com/bobluppes/graaf.git
    GIT_TAG 8b0701d56662ffa71cf312b970d7ee89b1240e69
)
set(SKIP_TESTS ON CACHE BOOL "" FORCE)
set(SKIP_EXAMPLES ON CACHE BOOL "" FORCE)
set(SKIP_BENCHMARKS ON CACHE BOOL "" FORCE)
set(SER20_BUILD_SANDBOX OFF CACHE BOOL "" FORCE)
FetchContent_Declare(
    ser20
    GIT_REPOSITORY https://github.com/royjacobson/ser20.git
    GIT_TAG        56f17ed05fe7e9f4c5fdb33c6fff9d1063bb5ff7  # v0.9.1
)
FetchContent_Declare(
    fmt
    GIT_REPOSITORY https://github.com/fmtlib/fmt.git
    GIT_TAG        11.2.0
)
FetchContent_Declare(
    googletest
    GIT_REPOSITORY https://github.com/google/googletest.git
    GIT_TAG        v1.15.2
)
set(INSTALL_GTEST OFF CACHE BOOL "" FORCE)
FetchContent_MakeAvailable(json ser20 fmt googletest)
FetchContent_Populate(graaflib)

enable_testing()
include(GoogleTest)

set(IFM_DIR ${CMAKE_CURRENT_SOURCE_DIR}/..)
set(ORCH_DIR ${IFM_DIR}/../Orchestrator)

# 1. Pure building blocks: StochasticProcesses.h only
add_executable(test_stochastic_processes test_stochastic_processes.cpp)
target_include_directories(test_stochastic_processes PRIVATE ${IFM_DIR})
target_link_libraries(test_stochastic_processes PRIVATE nlohmann_json::nlohmann_json ser20::ser20 GTest::gtest_main)
gtest_discover_tests(test_stochastic_processes)

# 2. The IFM delay/drop function classes (pull Information.h and the serialisation helpers)
add_executable(test_delay_drop_functions test_delay_drop_functions.cpp)
target_include_directories(test_delay_drop_functions PRIVATE ${IFM_DIR} ${ORCH_DIR} ${graaflib_SOURCE_DIR}/include)
target_link_libraries(test_delay_drop_functions PRIVATE nlohmann_json::nlohmann_json ser20::ser20 fmt::fmt-header-only GTest::gtest_main)
gtest_discover_tests(test_delay_drop_functions)

# 3. Throughput benchmark (not a test): ./bench_functions
add_executable(bench_functions bench_functions.cpp)
target_include_directories(bench_functions PRIVATE ${IFM_DIR} ${ORCH_DIR} ${graaflib_SOURCE_DIR}/include)
target_link_libraries(bench_functions PRIVATE nlohmann_json::nlohmann_json ser20::ser20 fmt::fmt-header-only)

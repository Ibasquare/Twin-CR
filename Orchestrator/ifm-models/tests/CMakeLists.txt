#
# Copyright (c) 2026, RTE (https://www.rte-france.com)
# See AUTHORS.md
# SPDX-License-Identifier: MPL-2.0
# This file is part of Twin-CR, a platform for real-time cyber-physical
# co-simulation of power systems.
#

# Standalone tests of the ifm-models library and of the core model interface (issue #88).
#
# They do not need the orchestrator (no NATS, ZMQ, ClickHouse, Dynawo): only header-only dependencies and GoogleTest are fetched.
#
#   cmake -S Orchestrator/ifm-models/tests -B build-ifm-tests -G Ninja -DCMAKE_BUILD_TYPE=Release
#   cmake --build build-ifm-tests && ctest --test-dir build-ifm-tests --output-on-failure
#   ./build-ifm-tests/bench_functions
cmake_minimum_required(VERSION 3.24)
project(ifm_tests CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS} -O2 -Wall -Wextra -pedantic")
add_compile_definitions(IFM_INSTALL_LIBDIR="lib")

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
    spdlog
    GIT_REPOSITORY https://github.com/gabime/spdlog.git
    GIT_TAG        v1.15.3
)
FetchContent_Declare(
    googletest
    GIT_REPOSITORY https://github.com/google/googletest.git
    GIT_TAG        v1.15.2
)
set(INSTALL_GTEST OFF CACHE BOOL "" FORCE)
set(SPDLOG_FMT_EXTERNAL ON CACHE BOOL "" FORCE)
FetchContent_MakeAvailable(json ser20 fmt spdlog googletest)
FetchContent_Populate(graaflib)

enable_testing()
include(GoogleTest)

set(MODELS_DIR ${CMAKE_CURRENT_SOURCE_DIR}/..)
set(IFM_DIR ${MODELS_DIR}/../InformationFlowModel)
set(ORCH_DIR ${MODELS_DIR}/../Orchestrator)
set(ALL_INCLUDES ${MODELS_DIR} ${IFM_DIR} ${ORCH_DIR} ${graaflib_SOURCE_DIR}/include)

# 1. Pure building blocks: StochasticProcesses.h (+ core Seeding.h)
add_executable(test_stochastic_processes test_stochastic_processes.cpp)
target_include_directories(test_stochastic_processes PRIVATE ${MODELS_DIR} ${IFM_DIR})
target_link_libraries(test_stochastic_processes PRIVATE nlohmann_json::nlohmann_json ser20 GTest::gtest_main)
gtest_discover_tests(test_stochastic_processes)

# 2. The model classes against the core interface headers
add_executable(test_delay_drop_functions test_delay_drop_functions.cpp)
target_include_directories(test_delay_drop_functions PRIVATE ${ALL_INCLUDES})
target_link_libraries(test_delay_drop_functions PRIVATE nlohmann_json::nlohmann_json ser20 fmt::fmt-header-only GTest::gtest_main)
gtest_discover_tests(test_delay_drop_functions)

# 2b. The queue delay function (track B) against queueing theory and composition along paths
add_executable(test_queueing test_queueing.cpp)
target_include_directories(test_queueing PRIVATE ${ALL_INCLUDES})
target_link_libraries(test_queueing PRIVATE nlohmann_json::nlohmann_json ser20 fmt::fmt-header-only GTest::gtest_main)
gtest_discover_tests(test_queueing)

# 3. The plugin route: the models built as a shared library (same sources as Orchestrator/ifm-models) loaded with dlopen
#    by a host that only contains the core registry; the host exports its symbols like orchestrator_exec does.
add_library(ifm_models_plugin_test SHARED ${MODELS_DIR}/Register.cpp)
target_include_directories(ifm_models_plugin_test PRIVATE ${ALL_INCLUDES} $<TARGET_PROPERTY:ser20,INTERFACE_INCLUDE_DIRECTORIES>)
target_link_libraries(ifm_models_plugin_test PRIVATE nlohmann_json::nlohmann_json fmt::fmt-header-only)

add_executable(test_registry_plugin test_registry_plugin.cpp ${IFM_DIR}/FunctionRegistry.cpp)
target_include_directories(test_registry_plugin PRIVATE ${ALL_INCLUDES})
target_link_libraries(test_registry_plugin PRIVATE nlohmann_json::nlohmann_json ser20 fmt::fmt-header-only spdlog::spdlog GTest::gtest_main ${CMAKE_DL_LIBS})
target_compile_definitions(test_registry_plugin PRIVATE IFM_MODELS_PLUGIN_PATH="$<TARGET_FILE:ifm_models_plugin_test>")
# Same export list as orchestrator_exec (Orchestrator/ifm-plugin-exports.list): registries and ser20 only
target_link_options(test_registry_plugin PRIVATE "LINKER:--dynamic-list=${MODELS_DIR}/../ifm-plugin-exports.list")
add_dependencies(test_registry_plugin ifm_models_plugin_test)
gtest_discover_tests(test_registry_plugin)

# 4. Throughput benchmark (not a test): ./bench_functions
add_executable(bench_functions bench_functions.cpp)
target_include_directories(bench_functions PRIVATE ${ALL_INCLUDES})
target_link_libraries(bench_functions PRIVATE nlohmann_json::nlohmann_json ser20 fmt::fmt-header-only)

# 5. National-scale benchmark (not a test): ./bench_national
add_executable(bench_national bench_national.cpp)
target_include_directories(bench_national PRIVATE ${ALL_INCLUDES})
target_link_libraries(bench_national PRIVATE nlohmann_json::nlohmann_json ser20 fmt::fmt-header-only)

# 6. Combined drop functions, contingency patterns and the network generator, with the registry and the models linked in
add_executable(test_network_generator test_network_generator.cpp ${IFM_DIR}/FunctionRegistry.cpp ${MODELS_DIR}/Register.cpp)
target_include_directories(test_network_generator PRIVATE ${ALL_INCLUDES})
target_link_libraries(test_network_generator PRIVATE nlohmann_json::nlohmann_json ser20 fmt::fmt-header-only spdlog::spdlog GTest::gtest_main ${CMAKE_DL_LIBS})
gtest_discover_tests(test_network_generator)

# 7. Command-line generator: ./ifm_generate_network graph.json -o cyber_config.json
add_executable(ifm_generate_network ${MODELS_DIR}/tools/ifm_generate_network.cpp)
target_include_directories(ifm_generate_network PRIVATE ${MODELS_DIR} ${IFM_DIR})
target_link_libraries(ifm_generate_network PRIVATE nlohmann_json::nlohmann_json)

#
# Copyright (c) 2025-2026, RTE (https://www.rte-france.com)
# See AUTHORS.md
# SPDX-License-Identifier: MPL-2.0
# This file is part of Twin-CR, a platform for real-time cyber-physical
# co-simulation of power systems.
#

cmake_minimum_required(VERSION 3.13)

# Release mode by default
if(NOT CMAKE_BUILD_TYPE)
    set(CMAKE_BUILD_TYPE Release CACHE STRING "Build type (Release, Debug...)" FORCE)
endif()

# Fetch 3rd parties (before setting warning flags to avoid spurious warnings from external libraries)
include(${CMAKE_CURRENT_SOURCE_DIR}/deps/CMakeLists.txt)

project(orchestrator_project)

# Set compile flags AFTER fetching dependencies to avoid warnings from them
set (CMAKE_CXX_FLAGS "-Wall -Wextra -pedantic -pthread")
set (CMAKE_CXX_FLAGS_RELEASE "-O3 -DNDEBUG")
set (CMAKE_CXX_FLAGS_DEBUG "-O0 -g")

# ORCHESTRATOR_DEBUG: compile the Orchestrator with Debug flags. The dependencies keep those of the build type (Release by default).
# This allows sharing the Dockerfile build-deps stage, and keeping the performance of the dependencies, by having only the orchestrator in Debug mode
option(ORCHESTRATOR_DEBUG "Build the Orchestrator (not its dependencies) with the Debug flags" OFF)
if(ORCHESTRATOR_DEBUG)
    string(TOUPPER "${CMAKE_BUILD_TYPE}" BUILD_TYPE_UPPER)
    set(CMAKE_CXX_FLAGS_${BUILD_TYPE_UPPER} "${CMAKE_CXX_FLAGS_DEBUG}")
endif()

# -O3
# -fsanitize=thread -g -O1
# -fsanitize=address -g -O1

# set(CMAKE_CXX_CLANG_TIDY "clang-tidy;-checks=\
#   clang-analyzer-*,\
#   bugprone-*,\
#   modernize-*,\
#   performance-*,\
#   readability-*,\
#   -modernize-pass-by-value,\
#   -modernize-use-trailing-return-type,\
#   -performance-avoid-endl,\
#   -performance-unnecessary-value-param,\
#   -readability-identifier-length,\
#   -readability-braces-around-statements,\
#   -bugprone-easily-swappable-parameters,\
#   ;-header-filter=^${CMAKE_SOURCE_DIR}/src/"
#   )

set(CMAKE_EXPORT_COMPILE_COMMANDS ON)  # Generates a compile_commands.json for clangd

option(ORCHESTRATOR_BUILD_TESTS "Build the orchestrator test executables and register them with CTest" OFF)
if(ORCHESTRATOR_BUILD_TESTS)
    enable_testing()
endif()

find_path(cppzmq_INCLUDE_DIR zmq.hpp REQUIRED)
find_library(ZMQ_LIBRARY zmq REQUIRED)

message(STATUS "Found cppzmq:" ${cppzmq_INCLUDE_DIR})
message(STATUS "Found ZMQ:" ${ZMQ_LIBRARY})

# Include subdirectories
add_subdirectory(Alarms)
add_subdirectory(AssetSimulator)
add_subdirectory(Broker)
add_subdirectory(Credentials)
add_subdirectory(CycosimInterface)
if(ORCHESTRATOR_BUILD_TESTS)
    add_subdirectory(testing)  # before DSL, whose tests link it
endif()
add_subdirectory(DSL)
add_subdirectory(DSLWebInterface)
add_subdirectory(DynawoInterface)
add_subdirectory(GameMasterInterface)
add_subdirectory(HmiInterface)
add_subdirectory(InformationFlowModel)
# Delay/drop models of the information flow model: bundled into the executable and/or built as a plugin
option(IFM_BUNDLE_MODELS "Link the ifm-models delay/drop functions into orchestrator_exec" ON)
option(IFM_BUILD_PLUGIN "Build libifm_models.so, loadable through [information_flow_model] plugins" ON)
if(IFM_BUILD_PLUGIN AND NOT (CMAKE_SYSTEM_NAME STREQUAL "Linux" OR APPLE))
    # Linux: shared library + GNU ld --dynamic-list on the executable; macOS: bundle + -bundle_loader (ifm-models)
    message(STATUS "IFM plugins are supported on Linux and macOS only: IFM_BUILD_PLUGIN forced OFF")
    set(IFM_BUILD_PLUGIN OFF CACHE BOOL "Build libifm_models.so, loadable through [information_flow_model] plugins" FORCE)
endif()
option(IFM_BUILD_TOOLS "Build and install the offline IFM network generator" ON)
add_subdirectory(ifm-models)
if(ORCHESTRATOR_BUILD_TESTS)
    add_subdirectory(ifm-models/tests)
endif()
add_subdirectory(Launcher)
add_subdirectory(Logger)
add_subdirectory(Orchestrator)
add_subdirectory(ProcessLauncher)
add_subdirectory(Replay)
add_subdirectory(ScenarioHandler)

# Add the main executable
# `make tests` builds and runs all the Orchestrator tests (not the tests of the dependencies)
if(ORCHESTRATOR_BUILD_TESTS)
    add_custom_target(tests
        COMMAND ${CMAKE_CTEST_COMMAND} --output-on-failure --label-regex "dsl|alarms|ifm"
        DEPENDS dsl_test alarm_test ${IFM_TEST_TARGETS}
        WORKING_DIRECTORY ${CMAKE_BINARY_DIR}
        COMMENT "Running the Orchestrator tests"
        VERBATIM
    )
endif()

add_executable(orchestrator_project main.cpp )
set_target_properties(${PROJECT_NAME} PROPERTIES OUTPUT_NAME "orchestrator_exec")

# cppzmq_INCLUDE_DIR must be marked as SYSTEM to avoid shadowing fetched dependencies
target_include_directories(orchestrator_project SYSTEM PUBLIC ${cppzmq_INCLUDE_DIR})

# Link the main executable with all libraries discovered in subdirectories
target_link_libraries(orchestrator_project PUBLIC
    launcher
    tomlplusplus::tomlplusplus
)
if(IFM_BUNDLE_MODELS)
    target_link_libraries(orchestrator_project PRIVATE ifm_models_bundled)
endif()
# Export the registry and ser20 symbols so that IFM plugins (dlopen) share them with the executable (see the list file)
if(IFM_BUILD_PLUGIN AND NOT APPLE)  # Mach-O executables export their global symbols by default
    target_link_options(orchestrator_project PRIVATE "LINKER:--dynamic-list=${CMAKE_CURRENT_SOURCE_DIR}/ifm-plugin-exports.list")
    set_property(TARGET orchestrator_project APPEND PROPERTY LINK_DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/ifm-plugin-exports.list)
endif()
target_compile_definitions(orchestrator_project PRIVATE MI_MALLOC_OVERRIDE=1)

# Stand-in for Dynawo, for the native runs of tests/native (benchmark, TSan)
option(ORCHESTRATOR_BUILD_MOCKS "Build mock_dynawo" OFF)
if(ORCHESTRATOR_BUILD_MOCKS)
    add_executable(mock_dynawo testing/MockDynawo.cpp)
    target_include_directories(mock_dynawo SYSTEM PRIVATE ${cppzmq_INCLUDE_DIR})
    target_link_libraries(mock_dynawo PRIVATE nlohmann_json::nlohmann_json pugixml::pugixml ${ZMQ_LIBRARY})
endif()

install (TARGETS orchestrator_project RUNTIME DESTINATION bin)

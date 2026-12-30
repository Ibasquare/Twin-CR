#
# Copyright (c) 2025-2026, RTE (https://www.rte-france.com)
# See AUTHORS.md
# SPDX-License-Identifier: MPL-2.0
# This file is part of Twin-CR, a platform for real-time cyber-physical
# co-simulation of power systems.
#

# CMake configuration for ScenarioHandler library

# Add the library
add_library(scenariohandler)

# Set the language explicitly to C++
set_target_properties(scenariohandler PROPERTIES LINKER_LANGUAGE CXX)

# Add the source files of this directory, and not those of its subdirectories: tests/ holds the test doubles of
# classes that the orchestrator links for real
file(GLOB SCENARIO_HANDLER_SOURCES
    ${CMAKE_CURRENT_SOURCE_DIR}/*.cpp
)

# Display the list of source files
message(STATUS "SCENARIO_HANDLER_SOURCES: ${SCENARIO_HANDLER_SOURCES}")

target_sources(scenariohandler PRIVATE ${SCENARIO_HANDLER_SOURCES})

# Include directories
target_include_directories(scenariohandler
    PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}
)

# Link the scenariohandler library
target_link_libraries(scenariohandler PUBLIC
    broker
    dynawointerface
    informationflowmodel
    )

# Tests of the commands of the information flow model, on the real handler and the real model (tests/). They run
# with the other model tests (`make ifm-tests`, label ifm), without NATS, ClickHouse or Dynawo: tests/TestDoubles.cpp
# stands for the three classes that would reach them.
if(ORCHESTRATOR_BUILD_TESTS)
    include(GoogleTest)
    set(SCENARIO_HANDLER_TESTS_DIR ${CMAKE_CURRENT_SOURCE_DIR}/tests)
    set(IFM_MODELS_DIR ${CMAKE_CURRENT_SOURCE_DIR}/../ifm-models)
    add_executable(ifm_test_scenario_handler
        ${SCENARIO_HANDLER_TESTS_DIR}/test_scenario_handler.cpp
        ${SCENARIO_HANDLER_TESTS_DIR}/TestDoubles.cpp
        ${IFM_MODELS_DIR}/Register.cpp
        ${IFM_MODELS_DIR}/PlausibilityCheck.cpp
        ${IFM_MODELS_DIR}/IntegrityCheck.cpp
        ${IFM_MODELS_DIR}/ForgedMessages.cpp
    )
    target_include_directories(ifm_test_scenario_handler PRIVATE ${SCENARIO_HANDLER_TESTS_DIR} ${IFM_MODELS_DIR})
    target_link_libraries(ifm_test_scenario_handler PRIVATE scenariohandler GTest::gtest_main)
    target_compile_definitions(ifm_test_scenario_handler PRIVATE IFM_EXAMPLES_DIR="${CMAKE_CURRENT_SOURCE_DIR}/../../docs/orchestrator/examples")
    gtest_discover_tests(ifm_test_scenario_handler TEST_PREFIX "ifm." PROPERTIES LABELS ifm)
    if(TARGET ifm-tests)
        add_dependencies(ifm-tests ifm_test_scenario_handler)
    endif()
    set(IFM_TEST_TARGETS ${IFM_TEST_TARGETS} ifm_test_scenario_handler PARENT_SCOPE)

    # Cost of the state commands and of the check of a scenario file on a network of the size of a national grid
    # (not a test, not built by default): make ifm_bench_scenario_handler && ./ScenarioHandler/ifm_bench_scenario_handler
    add_executable(ifm_bench_scenario_handler EXCLUDE_FROM_ALL
        ${SCENARIO_HANDLER_TESTS_DIR}/bench_scenario_handler.cpp
        ${SCENARIO_HANDLER_TESTS_DIR}/TestDoubles.cpp
        ${IFM_MODELS_DIR}/Register.cpp
        ${IFM_MODELS_DIR}/PlausibilityCheck.cpp
        ${IFM_MODELS_DIR}/IntegrityCheck.cpp
        ${IFM_MODELS_DIR}/ForgedMessages.cpp
    )
    target_include_directories(ifm_bench_scenario_handler PRIVATE ${SCENARIO_HANDLER_TESTS_DIR} ${IFM_MODELS_DIR})
    target_link_libraries(ifm_bench_scenario_handler PRIVATE scenariohandler)
endif()

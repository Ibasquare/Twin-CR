#
# Copyright (c) 2026, RTE (https://www.rte-france.com)
# See AUTHORS.md
# SPDX-License-Identifier: MPL-2.0
# This file is part of Twin-CR, a platform for real-time cyber-physical
# co-simulation of power systems.
#

# Tests of the ifm-models library and of the core model interface, built with ORCHESTRATOR_BUILD_TESTS.
# They run without NATS, ClickHouse or Dynawo: `make ifm-tests` builds and runs them and nothing else.

include(GoogleTest)

set(MODELS_DIR ${CMAKE_CURRENT_SOURCE_DIR}/..)
set(IFM_DIR ${MODELS_DIR}/../InformationFlowModel)
set(ORCH_DIR ${MODELS_DIR}/../Orchestrator)
set(ALL_INCLUDES ${MODELS_DIR} ${IFM_DIR} ${ORCH_DIR} ${graaflib_SOURCE_DIR}/include)

# 1. Pure building blocks: StochasticProcesses.h (+ core Seeding.h)
add_executable(ifm_test_stochastic_processes test_stochastic_processes.cpp)
target_include_directories(ifm_test_stochastic_processes PRIVATE ${MODELS_DIR} ${IFM_DIR})
target_link_libraries(ifm_test_stochastic_processes PRIVATE nlohmann_json::nlohmann_json ser20 GTest::gtest_main)
gtest_discover_tests(ifm_test_stochastic_processes TEST_PREFIX "ifm." PROPERTIES LABELS ifm)

# 2. The model classes against the core interface headers
add_executable(ifm_test_delay_drop_functions test_delay_drop_functions.cpp)
target_include_directories(ifm_test_delay_drop_functions PRIVATE ${ALL_INCLUDES})
target_link_libraries(ifm_test_delay_drop_functions PRIVATE nlohmann_json::nlohmann_json ser20 fmt::fmt-header-only GTest::gtest_main)
gtest_discover_tests(ifm_test_delay_drop_functions TEST_PREFIX "ifm." PROPERTIES LABELS ifm)

set(IFM_TEST_TARGETS ifm_test_stochastic_processes ifm_test_delay_drop_functions)

# 2b. The queue delay function against queueing theory and composition along paths
# FunctionRegistry.cpp: the mark of the message in progress (MessageMark.h), which the integrity functions use
add_executable(ifm_test_queueing test_queueing.cpp ${IFM_DIR}/FunctionRegistry.cpp)
target_include_directories(ifm_test_queueing PRIVATE ${ALL_INCLUDES})
target_link_libraries(ifm_test_queueing PRIVATE nlohmann_json::nlohmann_json ser20 fmt::fmt-header-only spdlog GTest::gtest_main ${CMAKE_DL_LIBS})
target_compile_definitions(ifm_test_queueing PRIVATE IFM_INSTALL_LIBDIR="lib")
gtest_discover_tests(ifm_test_queueing TEST_PREFIX "ifm." PROPERTIES LABELS ifm)
list(APPEND IFM_TEST_TARGETS ifm_test_queueing)

# 3. The plugin route: the models built as a shared library (same sources as Orchestrator/ifm-models) loaded with dlopen
#    by a host that only contains the core registry; the host exports its symbols like orchestrator_exec does.
#    Linux: shared library + GNU ld --dynamic-list on the host. macOS: bundle bound to the host with -bundle_loader
#    (Mach-O executables export their global symbols by default). Other platforms: not built.
if(CMAKE_SYSTEM_NAME STREQUAL "Linux" OR APPLE)
    add_executable(ifm_test_registry_plugin test_registry_plugin.cpp ${IFM_DIR}/FunctionRegistry.cpp)
    target_include_directories(ifm_test_registry_plugin PRIVATE ${ALL_INCLUDES})
    target_link_libraries(ifm_test_registry_plugin PRIVATE nlohmann_json::nlohmann_json ser20 fmt::fmt-header-only spdlog GTest::gtest_main ${CMAKE_DL_LIBS})

    if(APPLE)
        add_library(ifm_models_plugin_test MODULE ${MODELS_DIR}/Register.cpp ${MODELS_DIR}/PlausibilityCheck.cpp ${MODELS_DIR}/IntegrityCheck.cpp ${MODELS_DIR}/ForgedMessages.cpp)
        target_link_options(ifm_models_plugin_test PRIVATE "LINKER:-bundle_loader,$<TARGET_FILE:ifm_test_registry_plugin>")
        add_dependencies(ifm_models_plugin_test ifm_test_registry_plugin)
    else()
        add_library(ifm_models_plugin_test SHARED ${MODELS_DIR}/Register.cpp ${MODELS_DIR}/PlausibilityCheck.cpp ${MODELS_DIR}/IntegrityCheck.cpp ${MODELS_DIR}/ForgedMessages.cpp)
        # Same export list as orchestrator_exec (Orchestrator/ifm-plugin-exports.list): registries and ser20 only
        target_link_options(ifm_test_registry_plugin PRIVATE "LINKER:--dynamic-list=${MODELS_DIR}/../ifm-plugin-exports.list")
        add_dependencies(ifm_test_registry_plugin ifm_models_plugin_test)
    endif()
    target_include_directories(ifm_models_plugin_test PRIVATE ${ALL_INCLUDES} $<TARGET_PROPERTY:ser20,INTERFACE_INCLUDE_DIRECTORIES>)
    target_link_libraries(ifm_models_plugin_test PRIVATE nlohmann_json::nlohmann_json fmt::fmt-header-only)
    target_compile_definitions(ifm_test_registry_plugin PRIVATE IFM_MODELS_PLUGIN_PATH="$<TARGET_FILE:ifm_models_plugin_test>" IFM_INSTALL_LIBDIR="lib")
    gtest_discover_tests(ifm_test_registry_plugin TEST_PREFIX "ifm." PROPERTIES LABELS ifm)
    list(APPEND IFM_TEST_TARGETS ifm_test_registry_plugin ifm_models_plugin_test)
endif()

# 4. Throughput benchmark (not a test, not built by default): make ifm_bench_functions && ./ifm-models/tests/ifm_bench_functions
#    Linked with the core library for the rows that send a message through an element, and with the models for the
#    element of a network whose queue holds what it receives.
add_executable(ifm_bench_functions EXCLUDE_FROM_ALL bench_functions.cpp ${MODELS_DIR}/Register.cpp ${MODELS_DIR}/PlausibilityCheck.cpp ${MODELS_DIR}/IntegrityCheck.cpp ${MODELS_DIR}/ForgedMessages.cpp)
target_include_directories(ifm_bench_functions PRIVATE ${ALL_INCLUDES})
target_link_libraries(ifm_bench_functions PRIVATE informationflowmodel tomlplusplus::tomlplusplus nlohmann_json::nlohmann_json ser20 fmt::fmt-header-only)

# 5. National-scale benchmark (not a test, not built by default): make ifm_bench_national && ./ifm-models/tests/ifm_bench_national
add_executable(ifm_bench_national EXCLUDE_FROM_ALL bench_national.cpp ${MODELS_DIR}/IntegrityCheck.cpp ${MODELS_DIR}/ForgedMessages.cpp ${IFM_DIR}/FunctionRegistry.cpp)
target_include_directories(ifm_bench_national PRIVATE ${ALL_INCLUDES})
target_link_libraries(ifm_bench_national PRIVATE nlohmann_json::nlohmann_json ser20 fmt::fmt-header-only spdlog ${CMAKE_DL_LIBS})
target_compile_definitions(ifm_bench_national PRIVATE IFM_INSTALL_LIBDIR="lib")

# 6. Combined drop functions, contingency patterns and the network generator, with the registry and the models linked in
add_executable(ifm_test_network_generator test_network_generator.cpp ${IFM_DIR}/FunctionRegistry.cpp ${MODELS_DIR}/Register.cpp ${MODELS_DIR}/PlausibilityCheck.cpp ${MODELS_DIR}/IntegrityCheck.cpp ${MODELS_DIR}/ForgedMessages.cpp)
target_include_directories(ifm_test_network_generator PRIVATE ${ALL_INCLUDES})
target_link_libraries(ifm_test_network_generator PRIVATE nlohmann_json::nlohmann_json ser20 fmt::fmt-header-only spdlog GTest::gtest_main ${CMAKE_DL_LIBS})
target_compile_definitions(ifm_test_network_generator PRIVATE IFM_INSTALL_LIBDIR="lib")
gtest_discover_tests(ifm_test_network_generator TEST_PREFIX "ifm." PROPERTIES LABELS ifm)
list(APPEND IFM_TEST_TARGETS ifm_test_network_generator)

# 7. Corruption functions: the types of the core on a recorded sequence, the plausibility check and the integrity
#    functions of the models, with the registry and the models linked in
add_executable(ifm_test_integrity_functions test_integrity_functions.cpp ${IFM_DIR}/FunctionRegistry.cpp ${MODELS_DIR}/Register.cpp ${MODELS_DIR}/PlausibilityCheck.cpp ${MODELS_DIR}/IntegrityCheck.cpp ${MODELS_DIR}/ForgedMessages.cpp)
target_include_directories(ifm_test_integrity_functions PRIVATE ${ALL_INCLUDES})
target_link_libraries(ifm_test_integrity_functions PRIVATE nlohmann_json::nlohmann_json ser20 fmt::fmt-header-only spdlog GTest::gtest_main ${CMAKE_DL_LIBS})
target_compile_definitions(ifm_test_integrity_functions PRIVATE IFM_INSTALL_LIBDIR="lib" IFM_EXAMPLES_DIR="${MODELS_DIR}/../../docs/orchestrator/examples/4Bus")
gtest_discover_tests(ifm_test_integrity_functions TEST_PREFIX "ifm." PROPERTIES LABELS ifm)
list(APPEND IFM_TEST_TARGETS ifm_test_integrity_functions)

# Same entry point as `make dsl-tests`
add_custom_target(ifm-tests
    COMMAND ${CMAKE_CTEST_COMMAND} --output-on-failure --label-regex ifm
    DEPENDS ${IFM_TEST_TARGETS}
    WORKING_DIRECTORY ${CMAKE_BINARY_DIR}
    COMMENT "Running the information flow model tests"
)

set(IFM_TEST_TARGETS ${IFM_TEST_TARGETS} PARENT_SCOPE)

# 7. Contingency patterns in bursts, on a schedule, with a stall or with a recovery; registry and models linked in
add_executable(ifm_test_contingency_patterns test_contingency_patterns.cpp ${IFM_DIR}/FunctionRegistry.cpp ${MODELS_DIR}/Register.cpp ${MODELS_DIR}/PlausibilityCheck.cpp ${MODELS_DIR}/IntegrityCheck.cpp ${MODELS_DIR}/ForgedMessages.cpp)
target_include_directories(ifm_test_contingency_patterns PRIVATE ${ALL_INCLUDES})
target_link_libraries(ifm_test_contingency_patterns PRIVATE nlohmann_json::nlohmann_json ser20 fmt::fmt-header-only spdlog GTest::gtest_main ${CMAKE_DL_LIBS})
target_compile_definitions(ifm_test_contingency_patterns PRIVATE IFM_INSTALL_LIBDIR="lib")
gtest_discover_tests(ifm_test_contingency_patterns TEST_PREFIX "ifm." PROPERTIES LABELS ifm)
add_dependencies(ifm-tests ifm_test_contingency_patterns)
list(APPEND IFM_TEST_TARGETS ifm_test_contingency_patterns)
set(IFM_TEST_TARGETS ${IFM_TEST_TARGETS} PARENT_SCOPE)

# 8. Integrity contingencies: the patterns laid over the corruption functions of an element; registry and models linked in
add_executable(ifm_test_integrity_contingencies test_integrity_contingencies.cpp ${IFM_DIR}/FunctionRegistry.cpp ${MODELS_DIR}/Register.cpp ${MODELS_DIR}/PlausibilityCheck.cpp ${MODELS_DIR}/IntegrityCheck.cpp ${MODELS_DIR}/ForgedMessages.cpp)
target_include_directories(ifm_test_integrity_contingencies PRIVATE ${ALL_INCLUDES})
target_link_libraries(ifm_test_integrity_contingencies PRIVATE nlohmann_json::nlohmann_json ser20 fmt::fmt-header-only spdlog GTest::gtest_main ${CMAKE_DL_LIBS})
target_compile_definitions(ifm_test_integrity_contingencies PRIVATE IFM_INSTALL_LIBDIR="lib" IFM_ARGUS_CATALOGUE="${MODELS_DIR}/../../argus/src/features/ifl-diagram/types/contingencyPatterns.json")
gtest_discover_tests(ifm_test_integrity_contingencies TEST_PREFIX "ifm." PROPERTIES LABELS ifm)
add_dependencies(ifm-tests ifm_test_integrity_contingencies)
list(APPEND IFM_TEST_TARGETS ifm_test_integrity_contingencies)
set(IFM_TEST_TARGETS ${IFM_TEST_TARGETS} PARENT_SCOPE)

# 9. Integrity contingencies on the elements of a network: the graph and its elements under the event loop of the
#    orchestrator (the core library and the models; no broker connection, no logger, no grid simulator)
add_executable(ifm_test_element_contingencies test_element_contingencies.cpp ${MODELS_DIR}/Register.cpp ${MODELS_DIR}/PlausibilityCheck.cpp ${MODELS_DIR}/IntegrityCheck.cpp ${MODELS_DIR}/ForgedMessages.cpp)
target_include_directories(ifm_test_element_contingencies PRIVATE ${ALL_INCLUDES})
target_link_libraries(ifm_test_element_contingencies PRIVATE informationflowmodel tomlplusplus::tomlplusplus fmt::fmt-header-only GTest::gtest_main)
target_compile_definitions(ifm_test_element_contingencies PRIVATE IFM_EXAMPLES_DIR="${MODELS_DIR}/../../docs/orchestrator/examples/4Bus")
gtest_discover_tests(ifm_test_element_contingencies TEST_PREFIX "ifm." PROPERTIES LABELS ifm)
add_dependencies(ifm-tests ifm_test_element_contingencies)
list(APPEND IFM_TEST_TARGETS ifm_test_element_contingencies)
set(IFM_TEST_TARGETS ${IFM_TEST_TARGETS} PARENT_SCOPE)

# 10. Drop functions that decide from the message, and the selective loss: on their own and on the elements of the core
add_executable(ifm_test_selective_loss test_selective_loss.cpp ${MODELS_DIR}/Register.cpp ${MODELS_DIR}/PlausibilityCheck.cpp ${MODELS_DIR}/IntegrityCheck.cpp ${MODELS_DIR}/ForgedMessages.cpp)
target_include_directories(ifm_test_selective_loss PRIVATE ${ALL_INCLUDES})
target_link_libraries(ifm_test_selective_loss PRIVATE informationflowmodel tomlplusplus::tomlplusplus fmt::fmt-header-only GTest::gtest_main)
target_compile_definitions(ifm_test_selective_loss PRIVATE IFM_ARGUS_CATALOGUE="${MODELS_DIR}/../../argus/src/features/ifl-diagram/types/contingencyPatterns.json")
gtest_discover_tests(ifm_test_selective_loss TEST_PREFIX "ifm." PROPERTIES LABELS ifm)
add_dependencies(ifm-tests ifm_test_selective_loss)
list(APPEND IFM_TEST_TARGETS ifm_test_selective_loss)
set(IFM_TEST_TARGETS ${IFM_TEST_TARGETS} PARENT_SCOPE)

# 11. The plausibility check of a receiver: on its own, after the integrity functions, and on the elements of the core
add_executable(ifm_test_plausibility_check test_plausibility_check.cpp ${MODELS_DIR}/Register.cpp ${MODELS_DIR}/PlausibilityCheck.cpp ${MODELS_DIR}/IntegrityCheck.cpp ${MODELS_DIR}/ForgedMessages.cpp)
target_include_directories(ifm_test_plausibility_check PRIVATE ${ALL_INCLUDES})
target_link_libraries(ifm_test_plausibility_check PRIVATE informationflowmodel tomlplusplus::tomlplusplus fmt::fmt-header-only GTest::gtest_main)
target_compile_definitions(ifm_test_plausibility_check PRIVATE IFM_EXAMPLES_DIR="${MODELS_DIR}/../../docs/orchestrator/examples/4Bus")
gtest_discover_tests(ifm_test_plausibility_check TEST_PREFIX "ifm." PROPERTIES LABELS ifm)
add_dependencies(ifm-tests ifm_test_plausibility_check)
list(APPEND IFM_TEST_TARGETS ifm_test_plausibility_check)
set(IFM_TEST_TARGETS ${IFM_TEST_TARGETS} PARENT_SCOPE)

# 12. The backup path of an element: failover, return, availability, commands and dumps, on the elements of the core
add_executable(ifm_test_backup_path test_backup_path.cpp ${MODELS_DIR}/Register.cpp ${MODELS_DIR}/PlausibilityCheck.cpp ${MODELS_DIR}/IntegrityCheck.cpp ${MODELS_DIR}/ForgedMessages.cpp)
target_include_directories(ifm_test_backup_path PRIVATE ${ALL_INCLUDES})
target_link_libraries(ifm_test_backup_path PRIVATE informationflowmodel tomlplusplus::tomlplusplus fmt::fmt-header-only GTest::gtest_main)
gtest_discover_tests(ifm_test_backup_path TEST_PREFIX "ifm." PROPERTIES LABELS ifm)
add_dependencies(ifm-tests ifm_test_backup_path)
list(APPEND IFM_TEST_TARGETS ifm_test_backup_path)
set(IFM_TEST_TARGETS ${IFM_TEST_TARGETS} PARENT_SCOPE)

# 13. Non-credible messages and the integrity check: the mark, a message lost by a corruption function, the check on its
#     own and on the elements of the core
add_executable(ifm_test_integrity_check test_integrity_check.cpp ${MODELS_DIR}/Register.cpp ${MODELS_DIR}/PlausibilityCheck.cpp ${MODELS_DIR}/IntegrityCheck.cpp ${MODELS_DIR}/ForgedMessages.cpp)
target_compile_definitions(ifm_test_integrity_check PRIVATE IFM_EXAMPLES_DIR="${MODELS_DIR}/../../docs/orchestrator/examples/4Bus" IFM_SCHEMAS_DIR="${MODELS_DIR}/../../schemas/Orchestrator/Requests")
target_include_directories(ifm_test_integrity_check PRIVATE ${ALL_INCLUDES})
target_link_libraries(ifm_test_integrity_check PRIVATE informationflowmodel tomlplusplus::tomlplusplus fmt::fmt-header-only GTest::gtest_main)
gtest_discover_tests(ifm_test_integrity_check TEST_PREFIX "ifm." PROPERTIES LABELS ifm)
add_dependencies(ifm-tests ifm_test_integrity_check)
list(APPEND IFM_TEST_TARGETS ifm_test_integrity_check)

add_executable(ifm_test_forged_messages test_forged_messages.cpp ${MODELS_DIR}/Register.cpp ${MODELS_DIR}/PlausibilityCheck.cpp ${MODELS_DIR}/IntegrityCheck.cpp ${MODELS_DIR}/ForgedMessages.cpp)
target_include_directories(ifm_test_forged_messages PRIVATE ${ALL_INCLUDES})
target_link_libraries(ifm_test_forged_messages PRIVATE informationflowmodel tomlplusplus::tomlplusplus fmt::fmt-header-only GTest::gtest_main)
gtest_discover_tests(ifm_test_forged_messages TEST_PREFIX "ifm." PROPERTIES LABELS ifm)
add_dependencies(ifm-tests ifm_test_forged_messages)
list(APPEND IFM_TEST_TARGETS ifm_test_forged_messages)
set(IFM_TEST_TARGETS ${IFM_TEST_TARGETS} PARENT_SCOPE)

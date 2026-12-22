#
# Copyright (c) 2026, RTE (https://www.rte-france.com)
# See AUTHORS.md
# SPDX-License-Identifier: MPL-2.0
# This file is part of Twin-CR, a platform for real-time cyber-physical
# co-simulation of power systems.
#

# ifm-models: delay and drop models of the information flow model, outside the core.
#
# Two ways to use them, same sources:
#   - bundled: the object library ifm_models_bundled is linked into orchestrator_exec (option IFM_BUNDLE_MODELS, default ON);
#   - plugin:  the shared library libifm_models.so (option IFM_BUILD_PLUGIN, default ON) is loaded at run time through
#              [information_flow_model] plugins = ["libifm_models.so"] in config.toml, e.g. with IFM_BUNDLE_MODELS=OFF.
# The models only need the core headers; their symbols (registries, ser20 bindings) resolve against the executable.

include(GNUInstallDirs)

set(IFM_MODELS_SOURCES
    ${CMAKE_CURRENT_SOURCE_DIR}/Register.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/PlausibilityCheck.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/IntegrityCheck.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/ForgedMessages.cpp
)
set(IFM_MODELS_INCLUDE_DIRS
    ${CMAKE_CURRENT_SOURCE_DIR}
    ${CMAKE_CURRENT_SOURCE_DIR}/../InformationFlowModel
    ${CMAKE_CURRENT_SOURCE_DIR}/../Orchestrator
    ${graaflib_SOURCE_DIR}/include
)

# Header-only models: compile each header on its own (target ifm_models_headers_verify_interface_header_sets, not built by default).
# This checks they are self-contained and gives them a compile_commands.json for IDE
if(CMAKE_VERSION VERSION_GREATER_EQUAL 3.24)
    add_library(ifm_models_headers INTERFACE)
    target_sources(ifm_models_headers INTERFACE FILE_SET HEADERS BASE_DIRS ${CMAKE_CURRENT_SOURCE_DIR} FILES
        ${CMAKE_CURRENT_SOURCE_DIR}/ContingencyPatterns.h
        ${CMAKE_CURRENT_SOURCE_DIR}/IntegrityFunctions.h
        ${CMAKE_CURRENT_SOURCE_DIR}/NetworkGenerator.h
        ${CMAKE_CURRENT_SOURCE_DIR}/NetworkProfiles.h
        ${CMAKE_CURRENT_SOURCE_DIR}/Plausibility.h
        ${CMAKE_CURRENT_SOURCE_DIR}/QueueDelayFunction.h
        ${CMAKE_CURRENT_SOURCE_DIR}/QueueingProcesses.h
        ${CMAKE_CURRENT_SOURCE_DIR}/RelativeTimes.h
        ${CMAKE_CURRENT_SOURCE_DIR}/SelectiveDrop.h
        ${CMAKE_CURRENT_SOURCE_DIR}/StochasticDelayFunctions.h
        ${CMAKE_CURRENT_SOURCE_DIR}/StochasticDropFunctions.h
        ${CMAKE_CURRENT_SOURCE_DIR}/StochasticProcesses.h
    )
    target_include_directories(ifm_models_headers INTERFACE ${IFM_MODELS_INCLUDE_DIRS})
    target_include_directories(ifm_models_headers INTERFACE $<TARGET_PROPERTY:ser20,INTERFACE_INCLUDE_DIRECTORIES>)
    target_link_libraries(ifm_models_headers INTERFACE nlohmann_json::nlohmann_json fmt::fmt-header-only)
    set_target_properties(ifm_models_headers PROPERTIES VERIFY_INTERFACE_HEADER_SETS ON)
endif()

if(IFM_BUNDLE_MODELS)
    add_library(ifm_models_bundled OBJECT ${IFM_MODELS_SOURCES})
    target_include_directories(ifm_models_bundled PRIVATE ${IFM_MODELS_INCLUDE_DIRS})
    target_include_directories(ifm_models_bundled PRIVATE $<TARGET_PROPERTY:ser20,INTERFACE_INCLUDE_DIRECTORIES>)
    target_link_libraries(ifm_models_bundled PRIVATE nlohmann_json::nlohmann_json fmt::fmt-header-only)
endif()

if(IFM_BUILD_PLUGIN)
    if(APPLE)
        # macOS: a bundle whose undefined symbols are bound at link time against orchestrator_exec (-bundle_loader);
        # a MODULE is named .so on Darwin too. Mach-O executables export their global symbols by default.
        add_library(ifm_models MODULE ${IFM_MODELS_SOURCES})
        target_link_options(ifm_models PRIVATE "LINKER:-bundle_loader,$<TARGET_FILE:orchestrator_project>")
        add_dependencies(ifm_models orchestrator_project)
    else()
        add_library(ifm_models SHARED ${IFM_MODELS_SOURCES})
    endif()
    target_include_directories(ifm_models PRIVATE ${IFM_MODELS_INCLUDE_DIRS})
    # Not linked against ser20 or the core: those symbols resolve against the executable at dlopen, so that the
    # plugin shares the executable's registries and ser20 polymorphic bindings.
    target_include_directories(ifm_models PRIVATE $<TARGET_PROPERTY:ser20,INTERFACE_INCLUDE_DIRECTORIES>)
    target_link_libraries(ifm_models PRIVATE nlohmann_json::nlohmann_json fmt::fmt-header-only)
    set_target_properties(ifm_models PROPERTIES OUTPUT_NAME "ifm_models" PREFIX "lib")
    install(TARGETS ifm_models LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR})
endif()

if(IFM_BUILD_TOOLS)
    add_executable(ifm_generate_network tools/ifm_generate_network.cpp)
    target_include_directories(ifm_generate_network PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}
        ${CMAKE_CURRENT_SOURCE_DIR}/../InformationFlowModel
    )
    target_link_libraries(ifm_generate_network PRIVATE nlohmann_json::nlohmann_json)
    install(TARGETS ifm_generate_network RUNTIME DESTINATION bin)
endif()

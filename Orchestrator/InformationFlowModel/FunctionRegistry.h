/*
Copyright (c) 2025-2026, RTE (https://www.rte-france.com)
See AUTHORS.md
SPDX-License-Identifier: MPL-2.0
This file is part of Twin-CR, a platform for real-time cyber-physical
co-simulation of power systems.
*/

#ifndef IFM_FUNCTION_REGISTRY_H
#define IFM_FUNCTION_REGISTRY_H

#include "CorruptionFunctions.h"
#include "DelayFunctions.h"
#include "DropFunctions.h"

#include <nlohmann/json.hpp>

#include <functional>
#include <map>
#include <memory>
#include <string>
#include <vector>

/**
 * Model interface of the information flow model.
 *
 * The core knows nothing about particular delay, drop or corruption models: it asks the registries below to build a
 * function from the JSON object found in the cyber configuration file or in a Game Master command. Models register
 * themselves under the JSON "type" name with IFM_REGISTER_DELAY_FUNCTION / IFM_REGISTER_DROP_FUNCTION /
 * IFM_REGISTER_CORRUPTION_FUNCTION, from any translation unit: the core's own legacy functions (FunctionRegistry.cpp),
 * the models bundled in the executable (Orchestrator/ifm-models) or a shared library listed in
 * [information_flow_model] plugins and loaded with PluginLoader. Each kind of function has its own registry, so a
 * delay, a drop and a corruption function may share a type name.
 *
 * What a model must provide (the frozen interface):
 *   - a class deriving from DelayFunction, DropFunction or CorruptionFunction (DelayFunctions.h, DropFunctions.h,
 *     CorruptionFunctions.h): apply(), state(now), and for drop functions makesUnavailable(),
 *     nextAvailabilityTransition(now), availableAt(t);
 *   - ser20 serialisation of its whole state, RNGs included, registered with SER20_REGISTER_TYPE, so that dumps and
 *     replays work (a plugin must then be loaded before a dump is restored);
 *   - a factory taking the JSON object and a FunctionContext (seed of the function's random stream, derived as in
 *     Seeding.h, and the simulation time at which the function is created).
 * Registrations carry a priority: the core's legacy functions use kCorePriority, models use kModelPriority (the
 * default), so a model may take over a legacy name with a superset of its syntax whatever the static initialisation
 * order of the translation units. Among equal priorities the later registration wins (a plugin loaded at run time
 * replaces a bundled model of the same name). Every replacement is logged.
 */
namespace ifm {

struct FunctionContext {
    uint64_t seed;  // Seed of the random stream reserved for this function (one stream per function and element;
                    // an element gives each corruption function of its list a stream of its own)
    double now;     // Simulation time at creation (start of a stateful process)
    // Drop function that the new one replaces on the element, if any: a function may keep it and lay itself over it
    // for a while (see the patterns of Orchestrator/ifm-models). Null in the cyber configuration file.
    std::shared_ptr<DropFunction> replaced_drop_function = nullptr;
    // The description is only checked and the function is not kept (a command that is received). A factory may then
    // also refuse what depends on the moment, such as a time window that is already over; it must not refuse it when
    // the function is put in place, which for a command of a scenario happens at its time, with nobody to answer to.
    bool validate_only = false;
    // Where the function is: the vertex of its node, or of the node its link starts from, and whether it is on a link.
    // kNoVertex for an element outside a network graph. A function that acts by the element a message comes from
    // (the integrity check of Orchestrator/ifm-models) finds it from there and the path of the message.
    static constexpr uint64_t kNoVertex = ~uint64_t{0};
    uint64_t vertex = kNoVertex;
    bool link = false;
};

constexpr int kCorePriority = 0;     // Legacy functions of the core
constexpr int kModelPriority = 100;  // Models (bundled or plugins)

template <class Function>
class FunctionRegistry {
    public:
        using Factory = std::function<std::shared_ptr<Function>(const nlohmann::json& config, const FunctionContext& context)>;

        /** The single registry of the process (defined out of line so that plugins share it with the executable). */
        static FunctionRegistry& get();

        /**
         * Register 'factory' under 'type'; 'provider' names the component for the log (e.g. "core", "ifm-models").
         * Ignored if a registration with a higher priority already exists for 'type'.
         */
        void add(const std::string& type, Factory factory, const std::string& provider, int priority = kModelPriority);

        /** Build a function from its JSON description; throws std::invalid_argument for an unknown or missing "type". */
        std::shared_ptr<Function> create(const nlohmann::json& config, const FunctionContext& context) const;

        bool has(const std::string& type) const { return factories_.contains(type); }
        std::string provider(const std::string& type) const;
        std::vector<std::string> types() const;

    private:
        struct Entry {
            Factory factory;
            std::string provider;
            int priority;
        };
        std::map<std::string, Entry> factories_;
};

using DelayFunctionRegistry = FunctionRegistry<DelayFunction>;
using DropFunctionRegistry = FunctionRegistry<DropFunction>;
using CorruptionFunctionRegistry = FunctionRegistry<CorruptionFunction>;

/** Registers a factory at static-initialisation time (one statement, at namespace scope). */
struct DelayFunctionRegistration {
    DelayFunctionRegistration(const char* type, DelayFunctionRegistry::Factory factory, const char* provider, int priority = kModelPriority) {
        DelayFunctionRegistry::get().add(type, std::move(factory), provider, priority);
    }
};
struct DropFunctionRegistration {
    DropFunctionRegistration(const char* type, DropFunctionRegistry::Factory factory, const char* provider, int priority = kModelPriority) {
        DropFunctionRegistry::get().add(type, std::move(factory), provider, priority);
    }
};
struct CorruptionFunctionRegistration {
    CorruptionFunctionRegistration(const char* type, CorruptionFunctionRegistry::Factory factory, const char* provider, int priority = kModelPriority) {
        CorruptionFunctionRegistry::get().add(type, std::move(factory), provider, priority);
    }
};

#define IFM_REGISTRATION_CONCAT_(a, b) a##b
#define IFM_REGISTRATION_CONCAT(a, b) IFM_REGISTRATION_CONCAT_(a, b)
/** IFM_REGISTER_DELAY_FUNCTION("lognormal", "ifm-models", [](const nlohmann::json& c, const ifm::FunctionContext& x) { ... }); */
#define IFM_REGISTER_DELAY_FUNCTION(type, provider, factory) \
    static const ::ifm::DelayFunctionRegistration IFM_REGISTRATION_CONCAT(ifm_delay_registration_, __LINE__)(type, factory, provider)
#define IFM_REGISTER_DROP_FUNCTION(type, provider, factory) \
    static const ::ifm::DropFunctionRegistration IFM_REGISTRATION_CONCAT(ifm_drop_registration_, __LINE__)(type, factory, provider)
#define IFM_REGISTER_CORRUPTION_FUNCTION(type, provider, factory) \
    static const ::ifm::CorruptionFunctionRegistration IFM_REGISTRATION_CONCAT(ifm_corruption_registration_, __LINE__)(type, factory, provider)
/** Same, with an explicit priority (the core uses ::ifm::kCorePriority for its legacy functions). */
#define IFM_REGISTER_DELAY_FUNCTION_PRIORITY(type, provider, priority, factory) \
    static const ::ifm::DelayFunctionRegistration IFM_REGISTRATION_CONCAT(ifm_delay_registration_, __LINE__)(type, factory, provider, priority)
#define IFM_REGISTER_DROP_FUNCTION_PRIORITY(type, provider, priority, factory) \
    static const ::ifm::DropFunctionRegistration IFM_REGISTRATION_CONCAT(ifm_drop_registration_, __LINE__)(type, factory, provider, priority)
#define IFM_REGISTER_CORRUPTION_FUNCTION_PRIORITY(type, provider, priority, factory) \
    static const ::ifm::CorruptionFunctionRegistration IFM_REGISTRATION_CONCAT(ifm_corruption_registration_, __LINE__)(type, factory, provider, priority)

/**
 * Loads model plugins: shared libraries whose static initialisers register functions in the registries above.
 * A path is taken as given if absolute, else resolved against 'base_dir' (the simulation working directory) and then
 * against the directory of the running executable. Loading the same path twice is a no-op.
 */
class PluginLoader {
    public:
        static void load(const std::string& path, const std::string& base_dir);
        static const std::vector<std::string>& loaded();
};

}  // namespace ifm

#endif // IFM_FUNCTION_REGISTRY_H

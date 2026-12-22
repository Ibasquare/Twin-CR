/*
Copyright (c) 2025-2026, RTE (https://www.rte-france.com)
See AUTHORS.md
SPDX-License-Identifier: MPL-2.0
This file is part of Twin-CR, a platform for real-time cyber-physical
co-simulation of power systems.
*/

#include "FunctionRegistry.h"
#include "MessageMark.h"
#include "../utils/JsonExtension.h"

#include <spdlog/spdlog.h>

#ifndef _WIN32
#include <dlfcn.h>
#include <unistd.h>
#ifdef __APPLE__
#include <mach-o/dyld.h>
#endif
#endif

#include <algorithm>
#include <filesystem>
#include <sstream>
#include <stdexcept>

namespace ifm {

// The mark of the message in progress (MessageMark.h): defined here, in the core, which the models link against or
// resolve against as a plugin, so that there is one per thread whatever the models are built as
constinit thread_local uint8_t message_in_progress_mark = 0;

template <class Function>
FunctionRegistry<Function>& FunctionRegistry<Function>::get() {
    static FunctionRegistry instance;
    return instance;
}

template <class Function>
void FunctionRegistry<Function>::add(const std::string& type, Factory factory, const std::string& provider, int priority) {
    auto it = factories_.find(type);
    if (it != factories_.end()) {
        if (it->second.priority > priority) {
            // Static initialisation order is unspecified: a legacy core registration arriving after a model's must not win
            spdlog::debug("IFM registry: function type '{}' stays with {} (priority {}), ignoring {} (priority {})", type, it->second.provider, it->second.priority, provider, priority);
            return;
        }
        if (it->second.provider != provider) {
            spdlog::info("IFM registry: function type '{}' now provided by {} (was {})", type, provider, it->second.provider);
        }
    }
    factories_[type] = Entry{std::move(factory), provider, priority};
}

template <class Function>
std::shared_ptr<Function> FunctionRegistry<Function>::create(const nlohmann::json& config, const FunctionContext& context) const {
    if (!config.is_object() || !config.contains("type") || !config["type"].is_string()) {
        throw std::invalid_argument("Function config must be an object with a string 'type':\n" + config.dump());
    }
    std::string type = config["type"];
    auto it = factories_.find(type);
    if (it == factories_.end()) {
        std::ostringstream oss;
        oss << "Unknown function type '" << type << "'. Available types:";
        for (const auto& [name, entry] : factories_) oss << " " << name << " (" << entry.provider << ")";
        throw std::invalid_argument(oss.str());
    }
    return it->second.factory(config, context);
}

template <class Function>
std::string FunctionRegistry<Function>::provider(const std::string& type) const {
    auto it = factories_.find(type);
    return it == factories_.end() ? "" : it->second.provider;
}

template <class Function>
std::vector<std::string> FunctionRegistry<Function>::types() const {
    std::vector<std::string> names;
    for (const auto& [name, entry] : factories_) names.push_back(name);
    return names;
}

template class FunctionRegistry<DelayFunction>;
template class FunctionRegistry<DropFunction>;
template class FunctionRegistry<CorruptionFunction>;

// ---------------------------------------------------------------------------------------------------------------------
// Legacy functions of the core (syntax unchanged since the first versions of the cyber configuration file)
// ---------------------------------------------------------------------------------------------------------------------

IFM_REGISTER_DELAY_FUNCTION_PRIORITY("fixed", "core", kCorePriority, [](const nlohmann::json& config, const FunctionContext&) {
    double delay = config.at("delay");
    if (delay < 0) throw std::invalid_argument("Delay function 'fixed': delay must be non-negative");
    return std::make_shared<FixedDelay>(delay);
});

IFM_REGISTER_DELAY_FUNCTION_PRIORITY("gauss", "core", kCorePriority, [](const nlohmann::json& config, const FunctionContext& context) -> std::shared_ptr<DelayFunction> {
    double mean = get_or_default(config, {"mean"}, 1.0);
    double stddev = get_or_default(config, {"stddev"}, 1.0);
    if (stddev < 0) throw std::invalid_argument("Delay function 'gauss': stddev must be non-negative");
    if (stddev == 0) return std::make_shared<FixedDelay>(std::max(0.0, mean));  // std::normal_distribution requires stddev > 0
    return std::make_shared<GaussianDelay>(mean, stddev, context.seed);
});

IFM_REGISTER_DROP_FUNCTION_PRIORITY("fixed", "core", kCorePriority, [](const nlohmann::json& config, const FunctionContext&) {
    bool value = config.at("value");
    return std::make_shared<FixedDrop>(value);
});

IFM_REGISTER_DROP_FUNCTION_PRIORITY("random", "core", kCorePriority, [](const nlohmann::json& config, const FunctionContext& context) {
    double drop_rate = config.at("value");
    return std::make_shared<RandomDrop>(drop_rate, context.seed);
});

// Corruption functions: every type draws per message, with its likelihood, whether it acts. "zero_value",
// "shift_value" and "invert_factor" are read as integers, as they always were (a default written as an integer).

namespace {
double likelihoodOf(const nlohmann::json& config) {
    return get_or_default(config, {"likelihood"}, 1.0);
}

std::pair<double, double> noiseRangeOf(const nlohmann::json& config) {
    double noise_min = get_or_throw<double>(config, {"noise_min"});
    double noise_max = get_or_throw<double>(config, {"noise_max"});
    return {noise_min, noise_max};
}
}  // namespace

IFM_REGISTER_CORRUPTION_FUNCTION_PRIORITY("NoCorruption", "core", kCorePriority, [](const nlohmann::json& config, const FunctionContext& context) {
    return std::make_shared<NoCorruption>(context.seed, likelihoodOf(config));
});

IFM_REGISTER_CORRUPTION_FUNCTION_PRIORITY("RandomNoiseMeasurementCorruption", "core", kCorePriority, [](const nlohmann::json& config, const FunctionContext& context) {
    return std::make_shared<RandomNoiseMeasurementCorruption>(context.seed, likelihoodOf(config), noiseRangeOf(config));
});

IFM_REGISTER_CORRUPTION_FUNCTION_PRIORITY("RandomNoiseControlCorruption", "core", kCorePriority, [](const nlohmann::json& config, const FunctionContext& context) {
    return std::make_shared<RandomNoiseControlCorruption>(context.seed, likelihoodOf(config), noiseRangeOf(config));
});

IFM_REGISTER_CORRUPTION_FUNCTION_PRIORITY("ZeroOutMeasurementCorruption", "core", kCorePriority, [](const nlohmann::json& config, const FunctionContext& context) {
    double zero_value = get_or_default(config, {"zero_value"}, 0);
    return std::make_shared<ZeroOutMeasurementCorruption>(context.seed, likelihoodOf(config), zero_value);
});

IFM_REGISTER_CORRUPTION_FUNCTION_PRIORITY("ShiftMeasurementCorruption", "core", kCorePriority, [](const nlohmann::json& config, const FunctionContext& context) {
    double shift_value = get_or_default(config, {"shift_value"}, 0);
    return std::make_shared<ShiftMeasurementCorruption>(context.seed, likelihoodOf(config), shift_value);
});

IFM_REGISTER_CORRUPTION_FUNCTION_PRIORITY("InvertControlCorruption", "core", kCorePriority, [](const nlohmann::json& config, const FunctionContext& context) {
    double invert_factor = get_or_default(config, {"invert_factor"}, -1);
    return std::make_shared<InvertControlCorruption>(context.seed, likelihoodOf(config), invert_factor);
});

// ---------------------------------------------------------------------------------------------------------------------
// Plugins
// ---------------------------------------------------------------------------------------------------------------------

namespace {
std::vector<std::string>& loadedPlugins() {
    static std::vector<std::string> loaded;
    return loaded;
}

#ifndef _WIN32
std::filesystem::path executableDir() {
    char buffer[4096];
#ifdef __APPLE__
    uint32_t size = sizeof(buffer);
    if (_NSGetExecutablePath(buffer, &size) != 0) return std::filesystem::current_path();
    return std::filesystem::weakly_canonical(buffer).parent_path();
#else
    ssize_t n = readlink("/proc/self/exe", buffer, sizeof(buffer) - 1);
    if (n <= 0) return std::filesystem::current_path();
    buffer[n] = '\0';
    return std::filesystem::path(buffer).parent_path();
#endif
}
#endif
}  // namespace

void PluginLoader::load(const std::string& path, const std::string& base_dir) {
#ifdef _WIN32
    (void) path;
    (void) base_dir;
    throw std::invalid_argument("IFM plugins are not supported on Windows; use bundled models");
#else
    std::filesystem::path candidate(path);
    if (!candidate.is_absolute()) {
        std::filesystem::path in_base = std::filesystem::path(base_dir) / candidate;
        std::filesystem::path near_exe = executableDir() / candidate;
        std::filesystem::path in_install_lib = executableDir() / ".." / IFM_INSTALL_LIBDIR / candidate;
        if (std::filesystem::exists(in_base)) candidate = in_base;
        else if (std::filesystem::exists(near_exe)) candidate = near_exe;
        else if (std::filesystem::exists(in_install_lib)) candidate = in_install_lib;
        else throw std::invalid_argument("IFM plugin '" + path + "' not found in " + base_dir + ", next to the executable, nor in its ../" +
                                         std::string(IFM_INSTALL_LIBDIR) + " install directory");
    }
    std::string resolved = std::filesystem::weakly_canonical(candidate).string();
    for (const auto& already : loadedPlugins()) {
        if (already == resolved) return;
    }

    size_t delay_before = DelayFunctionRegistry::get().types().size();
    size_t drop_before = DropFunctionRegistry::get().types().size();
    size_t corruption_before = CorruptionFunctionRegistry::get().types().size();
    // RTLD_GLOBAL: the plugin's symbols join the global scope, as its ser20 polymorphic registrations expect
    void* handle = dlopen(resolved.c_str(), RTLD_NOW | RTLD_GLOBAL);
    if (!handle) {
        throw std::runtime_error("IFM plugin '" + resolved + "' could not be loaded: " + std::string(dlerror()));
    }
    loadedPlugins().push_back(resolved);
    spdlog::info("IFM plugin {} loaded: {} delay, {} drop and {} corruption function types registered (now {}, {} and {})", resolved,
                 DelayFunctionRegistry::get().types().size() - delay_before, DropFunctionRegistry::get().types().size() - drop_before,
                 CorruptionFunctionRegistry::get().types().size() - corruption_before,
                 DelayFunctionRegistry::get().types().size(), DropFunctionRegistry::get().types().size(), CorruptionFunctionRegistry::get().types().size());
#endif
}

const std::vector<std::string>& PluginLoader::loaded() {
    return loadedPlugins();
}

}  // namespace ifm

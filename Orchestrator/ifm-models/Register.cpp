/*
Copyright (c) 2025-2026, RTE (https://www.rte-france.com)
See AUTHORS.md
SPDX-License-Identifier: MPL-2.0
This file is part of Twin-CR, a platform for real-time cyber-physical
co-simulation of power systems.
*/

/**
 * Registration of the ifm-models functions in the core registries (FunctionRegistry.h).
 *
 * This translation unit is either linked into the orchestrator (bundled models, CMake option IFM_BUNDLE_MODELS) or
 * built into the shared library libifm_models.so and loaded at run time through [information_flow_model] plugins.
 * In both cases the static registrations below run when the code is loaded. PlausibilityCheck.cpp and
 * IntegrityCheck.cpp are linked with it.
 *
 * Every factory first resolves "relative_times" (RelativeTimes.h) against the activation time context.now.
 */

#include "ContingencyPatterns.h"
#include "ForgedMessages.h"
#include "FunctionRegistry.h"
#include "IntegrityCheck.h"
#include "IntegrityFunctions.h"
#include "IntegrityPatterns.h"
#include "PlausibilityCheck.h"
#include "RelativeTimes.h"
#include "SelectiveDrop.h"
#include "Seeding.h"
#include "StochasticDelayFunctions.h"
#include "StochasticDropFunctions.h"
#include "QueueDelayFunction.h"

#include <nlohmann/json.hpp>

#include <cstring>

namespace {

constexpr const char* kProvider = "ifm-models";

bool fifoOf(const nlohmann::json& config) {
    return config.value("fifo", false);
}

std::shared_ptr<DelayFunction> makeDistributionDelay(const ifm::ShiftedDistribution& distribution, const nlohmann::json& config, const ifm::FunctionContext& context) {
    return std::make_shared<ifm::DistributionDelay>(distribution, context.seed, fifoOf(config));
}

}  // namespace

// --- Delay functions ---------------------------------------------------------------------------------------------------

IFM_REGISTER_DELAY_FUNCTION("fixed", kProvider, [](const nlohmann::json& raw_config, const ifm::FunctionContext& context) -> std::shared_ptr<DelayFunction> {
        const nlohmann::json config = ifm::resolveRelativeTimes(raw_config, context.now);
    auto delay = ifm::TimeFunction::fromJson(config.at("delay"));
    if (delay.minValue() < 0) throw std::invalid_argument("Delay function 'fixed': delay must be non-negative");
    return std::make_shared<ifm::TimeVaryingFixedDelay>(delay, fifoOf(config));
});

IFM_REGISTER_DELAY_FUNCTION("gauss", kProvider, [](const nlohmann::json& raw_config, const ifm::FunctionContext& context) -> std::shared_ptr<DelayFunction> {
        const nlohmann::json config = ifm::resolveRelativeTimes(raw_config, context.now);
    double mean = config.value("mean", 1.0);
    double stddev = config.value("stddev", 1.0);
    double min_delay = config.value("min", 0.0);
    if (min_delay < 0) throw std::invalid_argument("Delay function 'gauss': min must be non-negative");
    if (stddev < 0) throw std::invalid_argument("Delay function 'gauss': stddev must be non-negative");
    if (stddev == 0)  // std::normal_distribution requires stddev > 0
        return std::make_shared<ifm::TimeVaryingFixedDelay>(ifm::TimeFunction(std::max(min_delay, mean)), fifoOf(config));
    return std::make_shared<ifm::ClampedGaussianDelay>(mean, stddev, context.seed, min_delay, fifoOf(config));
});

// {"type": "distribution", "distribution": {...}}
IFM_REGISTER_DELAY_FUNCTION("distribution", kProvider, [](const nlohmann::json& raw_config, const ifm::FunctionContext& context) {
        const nlohmann::json config = ifm::resolveRelativeTimes(raw_config, context.now);
    return makeDistributionDelay(ifm::ShiftedDistribution::fromJson(config.at("distribution")), config, context);
});

// Shorthand: the distribution type given directly as the delay function type
#define IFM_REGISTER_DISTRIBUTION_DELAY(name) \
    IFM_REGISTER_DELAY_FUNCTION(name, kProvider, [](const nlohmann::json& raw_config, const ifm::FunctionContext& context) { \
        const nlohmann::json config = ifm::resolveRelativeTimes(raw_config, context.now); \
        return makeDistributionDelay(ifm::ShiftedDistribution::fromJson(config), config, context); \
    })
IFM_REGISTER_DISTRIBUTION_DELAY("normal");
IFM_REGISTER_DISTRIBUTION_DELAY("lognormal");
IFM_REGISTER_DISTRIBUTION_DELAY("gamma");
IFM_REGISTER_DISTRIBUTION_DELAY("exponential");
IFM_REGISTER_DISTRIBUTION_DELAY("uniform");
IFM_REGISTER_DISTRIBUTION_DELAY("pareto");
IFM_REGISTER_DISTRIBUTION_DELAY("weibull");

// Queue: FIFO servers with link rate or service time, propagation, finite buffer and fluid background load
IFM_REGISTER_DELAY_FUNCTION("queue", kProvider, [](const nlohmann::json& raw_config, const ifm::FunctionContext& context) -> std::shared_ptr<DelayFunction> {
        const nlohmann::json config = ifm::resolveRelativeTimes(raw_config, context.now);
    return ifm::QueueDelay::fromJson(config, context.seed, context.now);
});

// A delay pattern acts on a queue, which takes it in place (QueueDelay::reconfigure): reaching this factory means the
// element has no queue.
IFM_REGISTER_DELAY_FUNCTION("pattern", kProvider, [](const nlohmann::json& config, const ifm::FunctionContext& context) -> std::shared_ptr<DelayFunction> {
    ifm::expandQueuePattern(config, nlohmann::json::object({{"link_rate_bps", 1.0}}), context.now);  // reports an invalid pattern first
    throw std::invalid_argument("Pattern '" + ifm::patterns::nameOf(config) + "' needs an element with a \"queue\" delay function");
});

// --- Drop functions ----------------------------------------------------------------------------------------------------

IFM_REGISTER_DROP_FUNCTION("random", kProvider, [](const nlohmann::json& raw_config, const ifm::FunctionContext& context) -> std::shared_ptr<DropFunction> {
        const nlohmann::json config = ifm::resolveRelativeTimes(raw_config, context.now);
    return std::make_shared<ifm::TimeVaryingRandomDrop>(ifm::TimeFunction::fromJson(config.at("value")), context.seed);
});

IFM_REGISTER_DROP_FUNCTION("gilbert_elliott", kProvider, [](const nlohmann::json& raw_config, const ifm::FunctionContext& context) -> std::shared_ptr<DropFunction> {
        const nlohmann::json config = ifm::resolveRelativeTimes(raw_config, context.now);
    return std::make_shared<ifm::GilbertElliottDrop>(ifm::GilbertElliottProcess::fromJson(config, context.seed, context.now));
});

IFM_REGISTER_DROP_FUNCTION("outage_repair", kProvider, [](const nlohmann::json& raw_config, const ifm::FunctionContext& context) -> std::shared_ptr<DropFunction> {
        const nlohmann::json config = ifm::resolveRelativeTimes(raw_config, context.now);
    return std::make_shared<ifm::OutageRepairDrop>(ifm::OutageRepairProcess::fromJson(config, context.seed, context.now));
});

// Loss of the messages selected by their source, identifier or kind (SelectiveDrop.h)
IFM_REGISTER_DROP_FUNCTION("selective", kProvider, [](const nlohmann::json& config, const ifm::FunctionContext& context) -> std::shared_ptr<DropFunction> {
    return ifm::SelectiveDrop::fromJson(config, context.seed);
});

// Several drop functions on one element; each gets its own random stream
IFM_REGISTER_DROP_FUNCTION("combined", kProvider, [](const nlohmann::json& config, const ifm::FunctionContext& context) -> std::shared_ptr<DropFunction> {
    if (!config.contains("functions") || !config.at("functions").is_array())
        throw std::invalid_argument("Drop function 'combined': give a list of 'functions'");
    std::vector<std::shared_ptr<DropFunction>> functions;
    uint64_t index = 0;
    for (const auto& member : config.at("functions")) {
        // Inside a combined function a pattern could never be cleared
        if (member.is_object() && member.value("type", std::string()) == "pattern")
            throw std::invalid_argument("Drop function 'combined': a pattern cannot be one of its 'functions'; send the pattern as the drop function itself");
        ifm::FunctionContext inner(context);
        inner.seed = ifm::splitmix64(context.seed + (++index));
        inner.replaced_drop_function = nullptr;
        functions.push_back(ifm::DropFunctionRegistry::get().create(member, inner));
    }
    return std::make_shared<ifm::CombinedDrop>(std::move(functions));
});

// A named contingency laid over the drop function that the element has, for a while (ContingencyPatterns.h)
IFM_REGISTER_DROP_FUNCTION("pattern", kProvider, [](const nlohmann::json& config, const ifm::FunctionContext& context) -> std::shared_ptr<DropFunction> {
    const ifm::DropPattern pattern = ifm::expandDropPattern(config, context.now);
    // What the pattern is laid over: the function of the element, without the patterns that are over (all of them for "clear")
    std::shared_ptr<DropFunction> base = context.replaced_drop_function;
    while (auto windowed = std::dynamic_pointer_cast<ifm::WindowedDrop>(base)) {
        if (!pattern.clear && context.now < windowed->to()) break;
        base = windowed->base();
    }
    if (pattern.clear) {
        if (base) return base;
        return std::make_shared<ifm::TimeVaryingRandomDrop>(ifm::TimeFunction(0.0), context.seed);  // nothing was there: loses nothing
    }
    // The contingency has its own random stream, different at each application
    uint64_t time_bits = 0;
    std::memcpy(&time_bits, &context.now, sizeof(time_bits));
    ifm::FunctionContext inner(context);
    inner.seed = ifm::splitmix64((context.seed ^ ifm::fnv1a64(pattern.name)) + time_bits);
    inner.now = pattern.from;
    inner.replaced_drop_function = nullptr;
    auto overlay = ifm::DropFunctionRegistry::get().create(pattern.function, inner);
    return std::make_shared<ifm::WindowedDrop>(std::move(base), std::move(overlay), pattern.from, pattern.to, pattern.name, context.now);
});

// --- Corruption functions ----------------------------------------------------------------------------------------------

// Integrity functions (IntegrityFunctions.h): one type per effect, all built from the same description
#define IFM_REGISTER_INTEGRITY_FUNCTION(name) \
    IFM_REGISTER_CORRUPTION_FUNCTION(name, kProvider, [](const nlohmann::json& config, const ifm::FunctionContext& context) -> std::shared_ptr<CorruptionFunction> { \
        return ifm::IntegrityFunction::fromJson(config, context.seed, context.now, context.validate_only); \
    })
IFM_REGISTER_INTEGRITY_FUNCTION("bias");
IFM_REGISTER_INTEGRITY_FUNCTION("gain");
IFM_REGISTER_INTEGRITY_FUNCTION("constant");
IFM_REGISTER_INTEGRITY_FUNCTION("drift");
IFM_REGISTER_INTEGRITY_FUNCTION("noise");
IFM_REGISTER_INTEGRITY_FUNCTION("spikes");
IFM_REGISTER_INTEGRITY_FUNCTION("frozen");
IFM_REGISTER_INTEGRITY_FUNCTION("replay");
IFM_REGISTER_INTEGRITY_FUNCTION("out_of_range");
IFM_REGISTER_INTEGRITY_FUNCTION("wrong_state");
IFM_REGISTER_INTEGRITY_FUNCTION("invalid_state");
IFM_REGISTER_INTEGRITY_FUNCTION("quality");

// A named integrity contingency (IntegrityPatterns.h): the integrity function it stands for, which the element lays
// over its own corruption functions. For "clear" the element ends its contingencies and keeps nothing: the description
// is checked here and a function without effect is returned.
IFM_REGISTER_CORRUPTION_FUNCTION("pattern", kProvider, [](const nlohmann::json& config, const ifm::FunctionContext& context) -> std::shared_ptr<CorruptionFunction> {
    // Messages injected at the node (ForgedMessages.h, ForgedMessages.cpp): the node sends them
    if (config.is_object() && config.contains("pattern") && config.at("pattern") == "forged_messages") return ifm::ForgedMessages::fromJson(config, context);
    const ifm::IntegrityPattern pattern = ifm::expandIntegrityPattern(config, context.now);
    if (pattern.clear) return std::make_shared<NoCorruption>(context.seed, 0.0);
    return ifm::IntegrityFunction::fromJson(pattern.function, context.seed, context.now, context.validate_only, "Pattern '" + pattern.name + "'");
});

// The plausibility check of a receiver (PlausibilityCheck.h): judges the values it selects, counts and acts on those it
// rejects. Its description and message path are in PlausibilityCheck.cpp, which is linked with this file.
IFM_REGISTER_CORRUPTION_FUNCTION("plausibility_check", kProvider, [](const nlohmann::json& config, const ifm::FunctionContext& context) -> std::shared_ptr<CorruptionFunction> {
    return ifm::PlausibilityCheckFunction::fromJson(config, context.seed);
});

// The integrity check of an element where the protection of the messages is verified (IntegrityCheck.h): what it does
// with a non-credible message. Its description and message path are in IntegrityCheck.cpp, which is linked with this
// file.
IFM_REGISTER_CORRUPTION_FUNCTION("integrity_check", kProvider, [](const nlohmann::json& config, const ifm::FunctionContext& context) -> std::shared_ptr<CorruptionFunction> {
    return ifm::IntegrityCheckFunction::fromJson(config, context);
});

// --- Plugin identification -------------------------------------------------------------------------------------------

extern "C" const char* ifm_models_version() {
    return "ifm-models 0.3";
}

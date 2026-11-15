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
 * In both cases the static registrations below run when the code is loaded.
 *
 * Every factory first resolves "relative_times" (RelativeTimes.h) against the activation time context.now.
 */

#include "FunctionRegistry.h"
#include "RelativeTimes.h"
#include "StochasticDelayFunctions.h"
#include "StochasticDropFunctions.h"
#include "QueueDelayFunction.h"

#include <nlohmann/json.hpp>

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

// Queue: FIFO servers with link rate or service time, propagation, finite buffer and fluid background load (track B)
IFM_REGISTER_DELAY_FUNCTION("queue", kProvider, [](const nlohmann::json& raw_config, const ifm::FunctionContext& context) -> std::shared_ptr<DelayFunction> {
        const nlohmann::json config = ifm::resolveRelativeTimes(raw_config, context.now);
    return ifm::QueueDelay::fromJson(config, context.seed, context.now);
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

// --- Plugin identification -------------------------------------------------------------------------------------------

extern "C" const char* ifm_models_version() {
    return "ifm-models 0.2";
}

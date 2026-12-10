/*
Copyright (c) 2025-2026, RTE (https://www.rte-france.com)
See AUTHORS.md
SPDX-License-Identifier: MPL-2.0
This file is part of Twin-CR, a platform for real-time cyber-physical
co-simulation of power systems.
*/

#ifndef IFM_STOCHASTIC_DELAY_FUNCTIONS_H
#define IFM_STOCHASTIC_DELAY_FUNCTIONS_H

#include "DelayFunctions.h"
#include "StochasticProcesses.h"

#include <algorithm>

/**
 * Delay functions of the ifm-models library. They implement the core interface of
 * DelayFunctions.h and are registered in Register.cpp under the JSON names given below.
 *
 * Causality: none of them returns a negative delay. Ordering: with "fifo": true a message is never delivered before
 * the previous message that crossed the same element, so a FIFO path never reorders.
 */
namespace ifm {

/**
 * Deterministic delay, possibly varying with simulation time. Replaces the core "fixed" (same syntax, plus time functions).
 *   {"type": "fixed", "delay": 0.1}
 *   {"type": "fixed", "delay": {"type": "ramp", "start": 100, "end": 160, "from": 0.1, "to": 2.0}, "fifo": true}
 */
class TimeVaryingFixedDelay: public DelayFunction {
    public:
        TimeVaryingFixedDelay(TimeFunction delay, bool fifo = false):
            delay_(std::move(delay)), fifo_(fifo) {}
        TimeVaryingFixedDelay() = default;  // Default constructor needed for deserialization

        void apply(InformationReceived& info) override {
            info.time_received += std::max(0.0, delay_(info.time_received));
            if (fifo_) info.time_received = fifo_guard_.enforce(info.time_received);
        }

        nlohmann::json state(double /*now*/) const override {
            if (!fifo_) return nlohmann::json::object();
            return {{"last_departure", fifo_guard_.lastDeparture()}};
        }

        template<class Archive>
        void serialize(Archive& ar) {
            ar(ser20::base_class<DelayFunction>(this), delay_, fifo_, fifo_guard_);
        }

    private:
        TimeFunction delay_{0.0};
        bool fifo_ = false;
        FifoGuard fifo_guard_;
};

/**
 * Gaussian jitter clamped at 'min' (default 0). Replaces the core "gauss" (same syntax, plus "min" and "fifo").
 *   {"type": "gauss", "mean": 0.1, "stddev": 0.01, "min": 0.0, "fifo": true}
 */
class ClampedGaussianDelay: public DelayFunction {
    public:
        ClampedGaussianDelay(double mean, double stddev, uint64_t seed, double min_delay = 0.0, bool fifo = false):
            distrib_{mean, stddev},
            rng_(seed),
            min_delay_(min_delay),
            fifo_(fifo) {}
        ClampedGaussianDelay() = default;  // Default constructor needed for deserialization

        void apply(InformationReceived& info) override {
            info.time_received += std::max(min_delay_, distrib_(rng_));
            if (fifo_) info.time_received = fifo_guard_.enforce(info.time_received);
        }

        nlohmann::json state(double /*now*/) const override {
            if (!fifo_) return nlohmann::json::object();
            return {{"last_departure", fifo_guard_.lastDeparture()}};
        }

        template<class Archive>
        void serialize(Archive& ar) {
            ar(ser20::base_class<DelayFunction>(this), distrib_, min_delay_, fifo_, fifo_guard_);
            serializeEngine(ar, rng_);
        }

    private:
        std::normal_distribution<double> distrib_;
        Rng rng_;
        double min_delay_ = 0.0;
        bool fifo_ = false;
        FifoGuard fifo_guard_;
};

/**
 * Random delay drawn from a non-negative distribution with physically meaningful, possibly time-varying parameters
 * (see ShiftedDistribution for the accepted distributions and their JSON).
 *   {"type": "lognormal", "mean": 0.12, "stddev": 0.04, "shift": 0.02, "fifo": true}
 *   {"type": "distribution", "distribution": {"type": "gamma", "mean": 0.12, "stddev": 0.04}, "fifo": true}
 */
class DistributionDelay: public DelayFunction {
    public:
        DistributionDelay(ShiftedDistribution distribution, uint64_t seed, bool fifo = false):
            distribution_(std::move(distribution)),
            rng_(seed),
            fifo_(fifo) {}
        DistributionDelay() = default;  // Default constructor needed for deserialization

        void apply(InformationReceived& info) override {
            info.time_received += distribution_.sample(rng_, info.time_received);
            if (fifo_) info.time_received = fifo_guard_.enforce(info.time_received);
        }

        nlohmann::json state(double now) const override {
            nlohmann::json s = {{"mean_delay", distribution_.mean(now)}};
            if (fifo_) s["last_departure"] = fifo_guard_.lastDeparture();
            return s;
        }

        const ShiftedDistribution& distribution() const { return distribution_; }

        template<class Archive>
        void serialize(Archive& ar) {
            ar(ser20::base_class<DelayFunction>(this), distribution_, fifo_, fifo_guard_);
            serializeEngine(ar, rng_);
        }

    private:
        ShiftedDistribution distribution_;
        Rng rng_;
        bool fifo_ = false;
        FifoGuard fifo_guard_;
};

}  // namespace ifm

SER20_REGISTER_TYPE(ifm::TimeVaryingFixedDelay);  // Necessary for polymorphic types
CHECK_SERIALIZABLE(ifm::TimeVaryingFixedDelay);
SER20_REGISTER_TYPE(ifm::ClampedGaussianDelay);
CHECK_SERIALIZABLE(ifm::ClampedGaussianDelay);
SER20_REGISTER_TYPE(ifm::DistributionDelay);
CHECK_SERIALIZABLE(ifm::DistributionDelay);

#endif // IFM_STOCHASTIC_DELAY_FUNCTIONS_H

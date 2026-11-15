/*
Copyright (c) 2025-2026, RTE (https://www.rte-france.com)
See AUTHORS.md
SPDX-License-Identifier: MPL-2.0
This file is part of Twin-CR, a platform for real-time cyber-physical
co-simulation of power systems.
*/

#ifndef DELAY_FUNCTIONS_H
#define DELAY_FUNCTIONS_H

#include "Information.h"
#include "SerialisationHelper.h"
#include "StochasticProcesses.h"

#include <algorithm>
#include <nlohmann/json.hpp>
#include <random>

/**
 * Abstract class for delay functions. Any delay function is expected to have an apply(info) method which modifies the time_received of an InformationReceived.
 *
 * Composition rule: delays of the elements of a path add up (each element shifts time_received by its own draw).
 * Causality rule: a delay function never moves time_received backwards; with 'fifo' enabled, it never delivers a
 * message before the previous message that crossed the same element.
 */
class DelayFunction {
    public:
        virtual ~DelayFunction() = default;

        virtual void apply(InformationReceived& info) = 0;

        /** Live state of the function (for the Game Master view and logs). Empty for memoryless functions. */
        virtual nlohmann::json state() const { return nlohmann::json::object(); }

        template<class Archive>
        void serialize(Archive& ar) {
            ar();
        }
};
SER20_REGISTER_TYPE(DelayFunction);  // Necessary for polymorphic types
CHECK_SERIALIZABLE(DelayFunction);

/**
 * Deterministic delay. The delay may vary with simulation time (TimeFunction), e.g. a ramp during a DoS.
 *   {"type": "fixed", "delay": 0.1}
 *   {"type": "fixed", "delay": {"type": "ramp", "start": 100, "end": 160, "from": 0.1, "to": 2.0}, "fifo": true}
 */
class FixedDelay: public DelayFunction {
    public:
        FixedDelay(double delay):
            delay_(delay) {}
        FixedDelay(ifm::TimeFunction delay, bool fifo = false):
            delay_(std::move(delay)), fifo_(fifo) {}
        FixedDelay() = default;  // Default constructor needed for deserialization

        void apply(InformationReceived& info) override {
            info.time_received += std::max(0.0, delay_(info.time_received));
            if (fifo_) info.time_received = fifo_guard_.enforce(info.time_received);
        }

        nlohmann::json state() const override {
            if (!fifo_) return nlohmann::json::object();
            return {{"last_departure", fifo_guard_.lastDeparture()}};
        }

        template<class Archive>
        void serialize(Archive& ar) {
            ar(ser20::base_class<DelayFunction>(this), delay_, fifo_, fifo_guard_);
        }

    private:
        ifm::TimeFunction delay_{0.0};
        bool fifo_ = false;
        ifm::FifoGuard fifo_guard_;
};
SER20_REGISTER_TYPE(FixedDelay);  // Necessary for polymorphic types
CHECK_SERIALIZABLE(FixedDelay);

/**
 * Legacy Gaussian jitter (kept for backward compatibility of configs and dumps).
 *   {"type": "gauss", "mean": 0.1, "stddev": 0.01}
 * Draws are clamped at 'min' (default 0) so that a message is never delivered before it was sent. Optional "fifo".
 * New configurations should prefer {"type": "distribution", ...} (DistributionDelay) which also offers lognormal,
 * gamma, exponential, uniform and Pareto delays with time-varying parameters.
 */
class GaussianDelay: public DelayFunction {
    public:
        GaussianDelay(double mean, double stddev, size_t seed, double min_delay = 0.0, bool fifo = false):
            distrib_{mean, stddev},
            rng_(seed),
            min_delay_(min_delay),
            fifo_(fifo) {}
        GaussianDelay() = default;  // Default constructor needed for deserialization

        void apply(InformationReceived& info) override {
            info.time_received += std::max(min_delay_, distrib_(rng_));
            if (fifo_) info.time_received = fifo_guard_.enforce(info.time_received);
        }

        nlohmann::json state() const override {
            if (!fifo_) return nlohmann::json::object();
            return {{"last_departure", fifo_guard_.lastDeparture()}};
        }

        template<class Archive>
        void serialize(Archive& ar) {
            ar(ser20::base_class<DelayFunction>(this), distrib_, rng_, min_delay_, fifo_, fifo_guard_);
        }

    private:
        std::normal_distribution<double> distrib_;
        std::mt19937 rng_;
        double min_delay_ = 0.0;
        bool fifo_ = false;
        ifm::FifoGuard fifo_guard_;
};
SER20_REGISTER_TYPE(GaussianDelay);  // Necessary for polymorphic types
CHECK_SERIALIZABLE(GaussianDelay);

/**
 * Random delay drawn from a non-negative distribution with physically meaningful, possibly time-varying parameters
 * (see ifm::ShiftedDistribution for the accepted distributions and their JSON).
 *   {"type": "distribution", "distribution": {"type": "lognormal", "mean": 0.12, "stddev": 0.04, "shift": 0.02}, "fifo": true}
 * Shorthand: the distribution type can be given directly as the delay function type:
 *   {"type": "lognormal", "mean": 0.12, "stddev": 0.04, "shift": 0.02, "fifo": true}
 */
class DistributionDelay: public DelayFunction {
    public:
        DistributionDelay(ifm::ShiftedDistribution distribution, uint64_t seed, bool fifo = false):
            distribution_(std::move(distribution)),
            rng_(seed),
            fifo_(fifo) {}
        DistributionDelay() = default;  // Default constructor needed for deserialization

        void apply(InformationReceived& info) override {
            info.time_received += distribution_.sample(rng_, info.time_received);
            if (fifo_) info.time_received = fifo_guard_.enforce(info.time_received);
        }

        nlohmann::json state() const override {
            nlohmann::json s = {{"mean_delay", distribution_.mean(0.0)}};
            if (fifo_) s["last_departure"] = fifo_guard_.lastDeparture();
            return s;
        }

        const ifm::ShiftedDistribution& distribution() const { return distribution_; }

        template<class Archive>
        void serialize(Archive& ar) {
            ar(ser20::base_class<DelayFunction>(this), distribution_, fifo_, fifo_guard_);
            ifm::serializeEngine(ar, rng_);
        }

    private:
        ifm::ShiftedDistribution distribution_;
        ifm::Rng rng_;
        bool fifo_ = false;
        ifm::FifoGuard fifo_guard_;
};
SER20_REGISTER_TYPE(DistributionDelay);  // Necessary for polymorphic types
CHECK_SERIALIZABLE(DistributionDelay);

enum class DelayFunctions {
    FixedDelay,
    GaussianDelay,
    DistributionDelay
};

[[maybe_unused]] static DelayFunctions stringToDelayFunction(const std::string& str) {
    if (str == "fixed") return DelayFunctions::FixedDelay;
    if (str == "gauss") return DelayFunctions::GaussianDelay;
    if (str == "distribution" || str == "normal" || str == "lognormal" || str == "gamma" || str == "exponential" || str == "uniform" || str == "pareto" || str == "weibull")
        return DelayFunctions::DistributionDelay;
    throw std::invalid_argument("Unknown delay function type " + str);
}

#endif // DELAY_FUNCTIONS_H

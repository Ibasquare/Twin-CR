/*
Copyright (c) 2025-2026, RTE (https://www.rte-france.com)
See AUTHORS.md
SPDX-License-Identifier: MPL-2.0
This file is part of Twin-CR, a platform for real-time cyber-physical
co-simulation of power systems.
*/

#ifndef IFM_STOCHASTIC_DROP_FUNCTIONS_H
#define IFM_STOCHASTIC_DROP_FUNCTIONS_H

#include "DropFunctions.h"
#include "StochasticProcesses.h"

/**
 * Drop functions of the ifm-models library. They implement the core interface of
 * DropFunctions.h and are registered in Register.cpp under the JSON names given below.
 */
namespace ifm {

/**
 * Independent (Bernoulli) loss with a drop rate that may vary with simulation time. Replaces the core "random".
 *   {"type": "random", "value": 0.01}
 *   {"type": "random", "value": {"type": "step", "time": 300, "before": 0.0, "after": 0.3}}
 */
class TimeVaryingRandomDrop: public DropFunction {
    public:
        TimeVaryingRandomDrop(TimeFunction drop_rate, uint64_t seed):
            drop_rate_(std::move(drop_rate)),
            rng_(seed) {
            if (drop_rate_.minValue() < 0 || drop_rate_.maxValue() > 1)
                throw std::invalid_argument("Drop function 'random': value must be in [0, 1]");
        }
        TimeVaryingRandomDrop() = default;  // Default constructor needed for deserialization

        bool apply(double time_received) override {
            return drop_rate_(time_received) > uniform_(rng_);
        }

        /** An element dropping (almost) everything is reported unavailable. A time-varying rate is a degradation, not an outage. */
        bool makesUnavailable() override {
            return drop_rate_.isConstant() && drop_rate_(0.0) >= 0.99;
        }

        nlohmann::json state(double /*now*/) const override {
            if (drop_rate_.isConstant()) return nlohmann::json::object();
            return {{"drop_rate", drop_rate_.toJson()}};
        }

        template<class Archive>
        void serialize(Archive& ar) {
            ar(ser20::base_class<DropFunction>(this), drop_rate_);
            serializeEngine(ar, rng_);
        }

    private:
        TimeFunction drop_rate_{0.0};
        Rng rng_;
        std::uniform_real_distribution<double> uniform_{0.0, 1.0};
};

/**
 * Bursty loss: two-state Markov-modulated Bernoulli loss (Gilbert-Elliott), see GilbertElliottProcess.
 *   {"type": "gilbert_elliott", "mean_good_duration": 600, "mean_bad_duration": 2, "p_loss_good": 0.0, "p_loss_bad": 1.0}
 * The element stays "available" (bursts are transient), so no CG is triggered by this function.
 */
class GilbertElliottDrop: public DropFunction {
    public:
        GilbertElliottDrop(GilbertElliottProcess process):
            process_(std::move(process)) {}
        GilbertElliottDrop() = default;  // Default constructor needed for deserialization

        bool apply(double time_received) override {
            return process_.sampleLoss(time_received);
        }

        bool makesUnavailable() override {
            return false;
        }

        nlohmann::json state(double now) const override {
            auto s = process_.state();
            s["stationary_loss_probability"] = process_.stationaryLossProbability(now);
            return s;
        }

        const GilbertElliottProcess& process() const { return process_; }

        template<class Archive>
        void serialize(Archive& ar) {
            ar(ser20::base_class<DropFunction>(this), process_);
        }

    private:
        GilbertElliottProcess process_;
};

/**
 * Outage / repair process: the element alternates between UP and DOWN periods, see OutageRepairProcess.
 *   {"type": "outage_repair",
 *    "up_duration":   {"type": "exponential", "mean": 36000},
 *    "down_duration": {"type": "lognormal", "mean": 600, "stddev": 300},
 *    "first_transition_at": 120}
 * While DOWN everything is dropped and the element is unavailable; the owning CommunicationElement schedules the
 * availability changes on the orchestrator queue so that MonitoredPaths see them (CG resend on recovery).
 */
class OutageRepairDrop: public DropFunction {
    public:
        OutageRepairDrop(OutageRepairProcess process):
            process_(std::move(process)) {}
        OutageRepairDrop() = default;  // Default constructor needed for deserialization

        bool apply(double time_received) override {
            return !process_.isUp(time_received);
        }

        bool makesUnavailable() override {
            return !process_.isUp();
        }

        double nextAvailabilityTransition(double now) const override {
            return process_.nextTransitionAfter(now);
        }

        bool availableAt(double t) override {
            return process_.isUp(t);
        }

        nlohmann::json state(double now) const override {
            auto s = process_.state();
            s["availability"] = process_.availability(now);
            return s;
        }

        const OutageRepairProcess& process() const { return process_; }

        template<class Archive>
        void serialize(Archive& ar) {
            ar(ser20::base_class<DropFunction>(this), process_);
        }

    private:
        OutageRepairProcess process_;
};

}  // namespace ifm

SER20_REGISTER_TYPE(ifm::TimeVaryingRandomDrop);  // Necessary for polymorphic types
CHECK_SERIALIZABLE(ifm::TimeVaryingRandomDrop);
SER20_REGISTER_TYPE(ifm::GilbertElliottDrop);
CHECK_SERIALIZABLE(ifm::GilbertElliottDrop);
SER20_REGISTER_TYPE(ifm::OutageRepairDrop);
CHECK_SERIALIZABLE(ifm::OutageRepairDrop);

#endif // IFM_STOCHASTIC_DROP_FUNCTIONS_H

/*
Copyright (c) 2025-2026, RTE (https://www.rte-france.com)
See AUTHORS.md
SPDX-License-Identifier: MPL-2.0
This file is part of Twin-CR, a platform for real-time cyber-physical
co-simulation of power systems.
*/

#ifndef DROP_FUNCTIONS_H
#define DROP_FUNCTIONS_H

#include "SerialisationHelper.h"
#include "StochasticProcesses.h"

#include <limits>
#include <nlohmann/json.hpp>
#include <random>

/**
 * Abstract class for drop functions. Any drop function is expected to have an apply(time_received) which returns 1 if the information is dropped, else 0.
 *
 * Composition rule: a message crossing a path survives if it survives every element, so the survival probability
 * of the path is the product of the survival probabilities of its elements (for independent elements).
 */
class DropFunction {
    public:
        virtual ~DropFunction() = default;

        virtual bool apply(double time_received) = 0;

        /**
         * Returns true if the drop function makes the node/link that it is applied to unavailable
         */
        virtual bool makesUnavailable() = 0;

        /**
         * For drop functions with an internal availability process: simulation time of the next change of
         * availability (infinity if none). The owning element schedules a check at that time.
         */
        virtual double nextAvailabilityTransition(double now) const { (void) now; return std::numeric_limits<double>::infinity(); }

        /**
         * For drop functions with an internal availability process: availability at time t (advances the process).
         */
        virtual bool availableAt(double t) { (void) t; return !makesUnavailable(); }

        /** Live state of the function (for the Game Master view and logs). Empty for memoryless functions. */
        virtual nlohmann::json state() const { return nlohmann::json::object(); }

        template<class Archive>
        void serialize(Archive& ar) {
            ar();
        }
};
SER20_REGISTER_TYPE(DropFunction);  // Necessary for polymorphic types
CHECK_SERIALIZABLE(DropFunction);

/**
 *   {"type": "fixed", "value": true}   drops everything (element unavailable)
 *   {"type": "fixed", "value": false}  drops nothing
 */
class FixedDrop: public DropFunction {
    public:
        FixedDrop(bool value):
            value_(value) {}
        FixedDrop() = default;  // Default constructor needed for deserialization

        bool apply(double time_received) override {
            (void) time_received;
            return value_;
        }

        bool makesUnavailable() override {
            return value_;
        }

        template<class Archive>
        void serialize(Archive& ar) {
            ar(ser20::base_class<DropFunction>(this), value_);
        }

    private:
        bool value_;
};
SER20_REGISTER_TYPE(FixedDrop);  // Necessary for polymorphic types
CHECK_SERIALIZABLE(FixedDrop);

/**
 * Independent (Bernoulli) loss with a drop rate that may vary with simulation time.
 *   {"type": "random", "value": 0.01}
 *   {"type": "random", "value": {"type": "step", "time": 300, "before": 0.0, "after": 0.3}}
 */
class RandomDrop: public DropFunction {
    public:
        RandomDrop(double drop_rate, size_t seed):
            RandomDrop(ifm::TimeFunction(drop_rate), seed) {}
        RandomDrop(ifm::TimeFunction drop_rate, size_t seed):
            drop_rate_(std::move(drop_rate)),
            distrib_{0, 1},
            rng_(seed) {
            if (drop_rate_.minValue() < 0 || drop_rate_.maxValue() > 1)
                throw std::invalid_argument("RandomDrop: drop rate must be in [0, 1]");
        }
        RandomDrop() = default;  // Default constructor needed for deserialization

        bool apply(double time_received) override {
            return drop_rate_(time_received) > distrib_(rng_);
        }

        /** An element dropping (almost) everything from t=0 on is reported unavailable. Time-varying rates do not change availability. */
        bool makesUnavailable() override {
            return drop_rate_.isConstant() && drop_rate_(0.0) >= 0.99;
        }

        nlohmann::json state() const override {
            if (drop_rate_.isConstant()) return nlohmann::json::object();
            return {{"drop_rate", drop_rate_.toJson()}};
        }

        template<class Archive>
        void serialize(Archive& ar) {
            ar(ser20::base_class<DropFunction>(this), drop_rate_, distrib_, rng_);
        }

    private:
        ifm::TimeFunction drop_rate_{0.0};
        std::uniform_real_distribution<double> distrib_;
        std::mt19937 rng_;
};
SER20_REGISTER_TYPE(RandomDrop);  // Necessary for polymorphic types
CHECK_SERIALIZABLE(RandomDrop);

/**
 * Bursty loss: two-state Markov-modulated Bernoulli loss (Gilbert-Elliott), see ifm::GilbertElliottProcess.
 *   {"type": "gilbert_elliott", "mean_good_duration": 600, "mean_bad_duration": 2, "p_loss_good": 0.0, "p_loss_bad": 1.0}
 * The element stays "available" (bursts are transient), so no CG is triggered by this function.
 */
class GilbertElliottDrop: public DropFunction {
    public:
        GilbertElliottDrop(ifm::GilbertElliottProcess process):
            process_(std::move(process)) {}
        GilbertElliottDrop() = default;  // Default constructor needed for deserialization

        bool apply(double time_received) override {
            return process_.sampleLoss(time_received);
        }

        bool makesUnavailable() override {
            return false;
        }

        nlohmann::json state() const override {
            auto s = process_.state();
            s["stationary_loss_probability"] = process_.stationaryLossProbability();
            return s;
        }

        const ifm::GilbertElliottProcess& process() const { return process_; }

        template<class Archive>
        void serialize(Archive& ar) {
            ar(ser20::base_class<DropFunction>(this), process_);
        }

    private:
        ifm::GilbertElliottProcess process_;
};
SER20_REGISTER_TYPE(GilbertElliottDrop);  // Necessary for polymorphic types
CHECK_SERIALIZABLE(GilbertElliottDrop);

/**
 * Outage / repair process: the element alternates between UP and DOWN periods, see ifm::OutageRepairProcess.
 *   {"type": "outage_repair",
 *    "up_duration":   {"type": "exponential", "mean": 36000},
 *    "down_duration": {"type": "lognormal", "mean": 600, "stddev": 300},
 *    "first_transition_at": 120}
 * While DOWN everything is dropped and the element is unavailable; the owning CommunicationElement schedules the
 * availability changes on the orchestrator queue so that MonitoredPaths see them (CG resend on recovery).
 */
class OutageRepairDrop: public DropFunction {
    public:
        OutageRepairDrop(ifm::OutageRepairProcess process):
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

        nlohmann::json state() const override {
            auto s = process_.state();
            s["availability"] = process_.availability();
            return s;
        }

        const ifm::OutageRepairProcess& process() const { return process_; }

        template<class Archive>
        void serialize(Archive& ar) {
            ar(ser20::base_class<DropFunction>(this), process_);
        }

    private:
        ifm::OutageRepairProcess process_;
};
SER20_REGISTER_TYPE(OutageRepairDrop);  // Necessary for polymorphic types
CHECK_SERIALIZABLE(OutageRepairDrop);

enum class DropFunctions {
    FixedDrop,
    RandomDrop,
    GilbertElliottDrop,
    OutageRepairDrop
};

[[maybe_unused]] static DropFunctions stringToDropFunction(const std::string& str) {
    if (str == "fixed") return DropFunctions::FixedDrop;
    if (str == "random") return DropFunctions::RandomDrop;
    if (str == "gilbert_elliott") return DropFunctions::GilbertElliottDrop;
    if (str == "outage_repair") return DropFunctions::OutageRepairDrop;
    throw std::invalid_argument("Unknown drop function type " + str);
}

#endif // DROP_FUNCTIONS_H

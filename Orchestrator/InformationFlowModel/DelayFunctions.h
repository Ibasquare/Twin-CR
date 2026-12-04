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

#include <nlohmann/json.hpp>
#include <algorithm>
#include <random>

/**
 * Abstract class for delay functions (part of the frozen model interface, see FunctionRegistry.h).
 * Any delay function is expected to have an apply(info) method which modifies the time_received of an InformationReceived.
 *
 * Composition rule: delays of the elements of a path add up (each element shifts time_received by its own draw).
 * Causality rule: a delay function must never move time_received backwards (asserted by CommunicationElement).
 */
class DelayFunction {
    public:
        virtual ~DelayFunction() = default;

        virtual void apply(InformationReceived& info) = 0;

        /**
         * Same as apply(), for delay functions that can also lose the message (a queue with a finite buffer):
         * returns true if the message is lost. The element calls this one; the default delegates to apply().
         */
        virtual bool applyWithLoss(InformationReceived& info) { apply(info); return false; }

        /** Live state of the function at simulation time now (for the Game Master view and logs). Empty for memoryless functions. */
        virtual nlohmann::json state(double now) const { (void) now; return nlohmann::json::object(); }

        /**
         * Called when the element is given a new delay function description 'config' while this function is in place
         * ('current_config' is the description it was created or last reconfigured with, 'now' the simulation time).
         * A stateful function may take the new description in place and keep its state (a queue keeps its backlog):
         * it then returns true and may rewrite 'config' to the description now in effect. With 'apply' false it only
         * checks: nothing changes. Returning false (the default) lets the element replace the function. Throws
         * std::invalid_argument on an invalid description.
         */
        virtual bool reconfigure(nlohmann::json& config, const nlohmann::json& current_config, double now, bool apply) {
            (void) config; (void) current_config; (void) now; (void) apply;
            return false;
        }

        template<class Archive>
        void serialize(Archive& ar) {
            ar();
        }
};
SER20_REGISTER_TYPE(DelayFunction);  // Necessary for polymorphic types
CHECK_SERIALIZABLE(DelayFunction);

// ---------------------------------------------------------------------------------------------------------------------
// Functions of the core: {"type": "fixed", "delay": 0.1} and {"type": "gauss", "mean": 0.1, "stddev": 0.01} (a negative
// draw counts as no delay). The bundled models (Orchestrator/ifm-models) replace them under the same names with a
// superset of the syntax.
// ---------------------------------------------------------------------------------------------------------------------

class FixedDelay: public DelayFunction {
    public:
        FixedDelay(double delay):
            delay_(delay) {}
        FixedDelay() = default;  // Default constructor needed for deserialization

        void apply(InformationReceived& info) override {
            info.time_received += delay_;
        }

        template<class Archive>
        void serialize(Archive& ar) {
            ar(ser20::base_class<DelayFunction>(this), delay_);
        }

    private:
        double delay_;
};
SER20_REGISTER_TYPE(FixedDelay);  // Necessary for polymorphic types
CHECK_SERIALIZABLE(FixedDelay);

class GaussianDelay: public DelayFunction {
    public:
        GaussianDelay(double mean, double stddev, size_t seed):
            distrib_{mean, stddev},
            rng_(seed) {}
        GaussianDelay() = default;  // Default constructor needed for deserialization

        void apply(InformationReceived& info) override {
            info.time_received += std::max(0.0, distrib_(rng_));
        }

        template<class Archive>
        void serialize(Archive& ar) {
            ar(ser20::base_class<DelayFunction>(this), distrib_, rng_);
        }

    private:
        std::normal_distribution<double> distrib_;
        std::mt19937 rng_;
};
SER20_REGISTER_TYPE(GaussianDelay);  // Necessary for polymorphic types
CHECK_SERIALIZABLE(GaussianDelay);

#endif // DELAY_FUNCTIONS_H

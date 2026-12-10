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

#include <nlohmann/json.hpp>
#include <limits>
#include <random>

/**
 * Abstract class for drop functions (part of the frozen model interface, see FunctionRegistry.h).
 * Any drop function is expected to have an apply(time_received) which returns 1 if the information is dropped, else 0.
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
         * availability after 'now' (infinity if none). The owning element schedules a check at that time.
         */
        virtual double nextAvailabilityTransition(double now) const { (void) now; return std::numeric_limits<double>::infinity(); }

        /**
         * For drop functions with an internal availability process: availability at time t (advances the process).
         */
        virtual bool availableAt(double t) { (void) t; return !makesUnavailable(); }

        /** Live state of the function at simulation time now (for the Game Master view and logs). Empty for memoryless functions. */
        virtual nlohmann::json state(double now) const { (void) now; return nlohmann::json::object(); }

        template<class Archive>
        void serialize(Archive& ar) {
            ar();
        }
};
SER20_REGISTER_TYPE(DropFunction);  // Necessary for polymorphic types
CHECK_SERIALIZABLE(DropFunction);

// ---------------------------------------------------------------------------------------------------------------------
// Legacy functions of the core: {"type": "fixed", "value": true} and {"type": "random", "value": 0.01}.
// The bundled models (Orchestrator/ifm-models) replace "random" under the same name with a superset of the syntax.
// ---------------------------------------------------------------------------------------------------------------------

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

class RandomDrop: public DropFunction {
    public:
        RandomDrop(double drop_rate, size_t seed):
            drop_rate_(drop_rate),
            distrib_{0, 1},
            rng_(seed) {}
        RandomDrop() = default;  // Default constructor needed for deserialization

        bool apply(double time_received) override {
            (void) time_received;
            return drop_rate_ > distrib_(rng_);
        }

        bool makesUnavailable() override {
            return drop_rate_ >= 0.99;
        }

        template<class Archive>
        void serialize(Archive& ar) {
            ar(ser20::base_class<DropFunction>(this), drop_rate_, distrib_, rng_);
        }

    private:
        double drop_rate_;
        std::uniform_real_distribution<double> distrib_;
        std::mt19937 rng_;
};
SER20_REGISTER_TYPE(RandomDrop);  // Necessary for polymorphic types
CHECK_SERIALIZABLE(RandomDrop);

#endif // DROP_FUNCTIONS_H

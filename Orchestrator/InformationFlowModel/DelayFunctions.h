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
#include <cstddef>
#include <limits>
#include <random>
#include <vector>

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

        /**
         * Holding. A function whose delay depends on something that is not over yet (the pause of the servers of a
         * queue, which a later command can end or move) may hold the message instead of giving it a time, when its
         * owner can keep it. The owner turns holding on; the function returns whether it can hold (default: no).
         * With holding off, the default, a function behaves as if these methods did not exist.
         *
         * With holding on, applyWithLoss() returns true for a held message as for a lost one, and wasHeld() then says
         * that it was a hold (reading it clears it). The function keeps, in the order it held them, what it needs to
         * give each message its time later; the owner keeps the messages, in the same order. nextRelease() is the
         * earliest simulation time at which the owner must come back (infinite while nothing is held); release(now)
         * gives the time (time_received) of each held message whose time no longer depends on anything unfinished at
         * 'now', by its index in that order, and keeps the others, in their order. After a reconfigure() that ends or
         * moves what they wait for, the owner calls release() again; the function says how it gives a time then
         * (QueueDelay: it schedules again what it saw since the pause was brought, see setHolding()). A released
         * message may come back lost (Released::lost): the owner drops it. What a function holds is part of its dump.
         * mayHold() is false while the function cannot hold a message: the owner keeps nothing then.
         */
        virtual bool setHolding(bool on) { (void) on; return false; }
        virtual bool wasHeld() { return false; }
        virtual bool mayHold() const { return false; }
        virtual size_t held() const { return 0; }
        virtual double nextRelease() const { return std::numeric_limits<double>::infinity(); }

        struct Released {
            size_t index;          // in the order of the messages held before the call
            double time_received;  // when the message leaves the function
            bool lost = false;     // the function lost it after all: it goes no further
        };
        virtual void release(double now, std::vector<Released>& released) { (void) now; (void) released; }

        /** What simulateUntil() changed, for undoUnlessEntered(). */
        struct Simulation {
            bool changed = false;  // nothing to undo otherwise
            double until = 0.0;    // what the function had before
            bool draining = false;
            uint64_t seen = 0;     // the messages it had seen
        };

        /**
         * Messages injected at a node (MessageInjection.h) reach the element: a function that does not see the
         * messages one by one (a queue in its steady state) sees them one by one for the arrivals before 'until' at
         * least, and then until what they left has gone. The default does nothing. Called for each injected message
         * that reaches the element, before the element applies it; returns what it changed.
         */
        virtual Simulation simulateUntil(double until, double now) { (void) until; (void) now; return {}; }

        /**
         * After the element applied the injected message that simulateUntil() was called for: if the message did not
         * enter the function (the element lost it before, or it went through the other one of a link and its backup),
         * what simulateUntil() changed is undone. The default does nothing.
         */
        virtual void undoUnlessEntered(const Simulation& before) { (void) before; }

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

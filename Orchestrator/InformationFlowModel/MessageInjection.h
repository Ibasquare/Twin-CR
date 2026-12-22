/*
Copyright (c) 2026, RTE (https://www.rte-france.com)
See AUTHORS.md
SPDX-License-Identifier: MPL-2.0
This file is part of Twin-CR, a platform for real-time cyber-physical
co-simulation of power systems.
*/

#ifndef IFM_MESSAGE_INJECTION_H
#define IFM_MESSAGE_INJECTION_H

#include "CorruptionFunctions.h"
#include "Information.h"
#include "SerialisationHelper.h"

#include <cmath>
#include <cstdint>
#include <optional>
#include <sstream>
#include <stdexcept>
#include <string>

namespace ifm {

/**
 * A contingency that sends messages of its own from the node it is laid over (part of the model interface, see
 * FunctionRegistry.h; the pattern "forged_messages" of Orchestrator/ifm-models is one).
 *
 * It is a corruption function of the node, laid over its functions as the other contingencies are, so that the node
 * lists it in its state, keeps it in a dump and removes it at its end or at a "clear". It changes no message that
 * crosses the node. The node sends its messages (CommunicationElement): at nextEmission() it asks for the next one
 * with take(), and sends it from the node to destination(), on the path the network gives
 * (NetworkGraph::getPath). Such a message is a message of the model from the node on: it crosses the functions of
 * the node and of every element after it, can wait, be held or be lost, and meets the checks. It starts its path with
 * the mark mark() (MessageMark.h), which has message_mark::kForged. A filler message (Message::filler) also has
 * message_mark::kFiller: it is never delivered, recorded or published; where its path ends it is discarded.
 *
 * The node tells the contingency what became of each of its messages whose path ends while the contingency is on the
 * node (ended()): it reached its destination, a function rejected it (an integrity check, message_mark::kLost), or it
 * was lost (a drop function, a full buffer, an element out of service). A message whose path ends when it is sent is
 * told to the contingency that sends it; a message that an element holds carries the identity() of its contingency
 * and is told, when its path ends, to the contingency of that identity on the node it started from, if there is one
 * still: a message of a contingency that is over is counted nowhere.
 *
 * The rates of the contingencies of a model that are not over, in force or to come, add up to kMaxTotalRate at most:
 * the node refuses one that would go beyond (CommunicationElement::setCorruptionFunctions).
 */
class MessageInjection : public CorruptionFunction {
    public:
        MessageInjection() = default;  // for deserialization
        /** 'seed' is the seed of the contingency, which no other contingency of its node has: its identity(). */
        MessageInjection(uint64_t seed) : CorruptionFunction(seed, 0.0), identity_(seed) {}

        /** One message to send. */
        struct Message {
            bool control = false;  // a ControlReceived, else a MeasurementReceived
            bool filler = false;   // a filler message: never delivered
            std::string id;
            std::string topic;
            Value value;
            std::optional<tase2::Tase2Extension> tase2_data;
        };

        enum class Outcome { kReached, kRejected, kLost };

        /**
         * The identifier and topic of a filler message, which no receiver knows; never published by a node. Short
         * enough to be kept inside a std::string without an allocation.
         */
        static constexpr const char* kFillerId = "forged_filler";

        /** The most messages per second that the contingencies of a model that are not over send together. */
        static constexpr double kMaxTotalRate = 20000.0;

        /**
         * The rates are added in millionths of a message per second, as integers, so that a sum is exact whatever the
         * order of the additions and removals: a rate counts as its nearest millionth (unitsOf()).
         */
        static constexpr int64_t kUnitsPerMessage = 1000000;
        static constexpr int64_t kMaxTotalUnits = static_cast<int64_t>(kMaxTotalRate) * kUnitsPerMessage;
        static int64_t unitsOf(double rate) { return std::llround(rate * static_cast<double>(kUnitsPerMessage)); }

        /** rate() in the units of the sums (unitsOf()). */
        int64_t rateUnits() const { return unitsOf(rate()); }

        /** A contingency that would take the forged messages of the model beyond kMaxTotalRate. */
        struct BeyondTheBound : std::invalid_argument {
            using std::invalid_argument::invalid_argument;
        };

        /** Why a contingency is refused when the contingencies of the model would send 'total' (unitsOf()) messages per second. */
        static std::string totalRefusal(int64_t total) {
            std::ostringstream message;
            message.precision(15);
            message << "the forged messages of the model would total " << static_cast<double>(total) / static_cast<double>(kUnitsPerMessage)
                    << " messages per second, above the bound of " << kMaxTotalRate
                    << " messages per second for the contingencies that are not over (in force or to come): a larger volume is a flood,"
                    << " which the pattern \"ddos\" models as the \"delay_function\" of the elements it loads";
            return message.str();
        }

        /** It changes no message that crosses its node. */
        void apply(MeasurementReceived& info) final { (void) info; }
        void apply(ControlReceived& info) final { (void) info; }

        /** The node the messages go to. */
        virtual const std::string& destination() const = 0;

        /** The mark the messages start their path with: kForged, and kNonCredible for non-credible ones. */
        virtual uint8_t mark() const = 0;

        /** The simulation time of the next message; infinite when there is none left. */
        virtual double nextEmission() const = 0;

        /** The message to send at nextEmission(); the next one comes after it. */
        virtual void take(Message& message) = 0;

        /** Messages per second, from the start of its window to its end (endsAt()). */
        virtual double rate() const = 0;

        /** Which contingency of its node it is: kept with each of its messages that an element holds. */
        uint64_t identity() const { return identity_; }

        /** What became of one of its messages. */
        virtual void ended(Outcome outcome) = 0;

        template<class Archive>
        void serialize(Archive& ar) {
            ar(ser20::base_class<CorruptionFunction>(this), identity_);
        }

    private:
        uint64_t identity_ = 0;
};

}  // namespace ifm

SER20_REGISTER_TYPE(ifm::MessageInjection);  // Necessary for polymorphic types
CHECK_SERIALIZABLE(ifm::MessageInjection);

#endif  // IFM_MESSAGE_INJECTION_H

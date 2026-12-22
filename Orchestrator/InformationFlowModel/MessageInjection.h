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

#include <cstdint>
#include <optional>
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
 * was lost (a drop function, a full buffer, an element out of service). It finds the contingency of a message from the
 * node the path starts with and owns().
 */
class MessageInjection : public CorruptionFunction {
    public:
        MessageInjection() = default;  // for deserialization
        MessageInjection(uint64_t seed) : CorruptionFunction(seed, 0.0) {}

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

        /** The identifier and topic of a filler message, which no receiver knows; never published by a node. */
        static constexpr const char* kFillerId = "forged_messages_filler";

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

        /** Whether a message whose path ends is one of its own (its destination, identifier, topic and filler mark). */
        virtual bool owns(const std::string& id, const std::string& topic, const std::string& destination, bool filler) const = 0;

        /** What became of one of its messages. */
        virtual void ended(Outcome outcome) = 0;

        template<class Archive>
        void serialize(Archive& ar) {
            ar(ser20::base_class<CorruptionFunction>(this));
        }
};

}  // namespace ifm

SER20_REGISTER_TYPE(ifm::MessageInjection);  // Necessary for polymorphic types
CHECK_SERIALIZABLE(ifm::MessageInjection);

#endif  // IFM_MESSAGE_INJECTION_H

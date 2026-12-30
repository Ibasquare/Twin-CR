/*
Copyright (c) 2026, RTE (https://www.rte-france.com)
See AUTHORS.md
SPDX-License-Identifier: MPL-2.0
This file is part of Twin-CR, a platform for real-time cyber-physical
co-simulation of power systems.
*/

#ifndef IFM_FORGED_MESSAGES_H
#define IFM_FORGED_MESSAGES_H

#include "FunctionRegistry.h"
#include "MessageInjection.h"

#include <nlohmann/json.hpp>
#include <ser20/types/string.hpp>
#include <ser20/types/vector.hpp>

#include <cstdint>
#include <limits>
#include <memory>
#include <string>
#include <vector>

/**
 * The integrity contingency "forged_messages": messages that nobody sent, injected at a node of the network
 * (MessageInjection.h), sent in "corruption_functions" to the node:
 *
 *   {"type": "pattern", "pattern": "forged_messages", "destination": "SCADA", "rate": 2000,
 *    "credibility": "non_credible",                       // default; or "credible"
 *    "messages": [{"id": "B1_U_value", "topic": "substation_1", "value": 0.0,
 *                  "kind": "measurement",                 // default; or "control"
 *                  "validity": "good"}],                  // optional: "good", "invalid" or "questionable"
 *    "delay": 0, "duration": 30}
 *
 * The k-th message (k = 0, 1, ...) is sent at from + k / rate, from = the time of the command + delay, while it is
 * before from + duration: rate x duration messages to one message. Without "messages" each one is a filler message
 * (kFillerId), which no receiver knows: it loads the elements on its path and is discarded where its path ends. With
 * "messages" the messages of the list are sent in turn, each one delivered as a message of its topic is if nothing
 * loses it. The state counts the messages sent and what became of them (MessageInjection::ended).
 */

namespace ifm {

class ForgedMessages : public MessageInjection {
    public:
        /**
         * The largest rate of one contingency, in messages per second, which is also the bound of the forged messages
         * of the whole model (MessageInjection::kMaxTotalRate): a larger volume is what the queue pattern "ddos" models.
         */
        static constexpr double kMaxRate = MessageInjection::kMaxTotalRate;
        /** The most messages in "messages". */
        static constexpr size_t kMaxListed = 1000;

        struct Listed {
            std::string id;
            std::string topic;
            Value value;
            bool control = false;
            int validity = -1;  // TASE.2 validity of the message; -1: the message has no TASE.2 data

            template <class Archive>
            void serialize(Archive& ar) {
                ar(id, topic, value, control, validity);
            }
        };

        ForgedMessages() = default;  // for deserialization
        explicit ForgedMessages(uint64_t seed) : MessageInjection(seed) {}

        /** Builds the contingency from its description at the time of the command; throws std::invalid_argument with what to write instead. */
        static std::shared_ptr<ForgedMessages> fromJson(const nlohmann::json& config, const FunctionContext& context);

        const std::string& destination() const override { return destination_; }
        uint8_t mark() const override;
        double nextEmission() const override;
        void take(Message& message) override;
        double rate() const override { return rate_; }
        void ended(Outcome outcome) override;

        double endsAt() const override { return to_; }
        nlohmann::json state(double now) const override;

        uint64_t sent() const { return sent_; }

        template <class Archive>
        void serialize(Archive& ar) {
            ar(ser20::base_class<MessageInjection>(this), destination_, rate_, non_credible_, from_, to_, messages_, next_, sent_, reached_, rejected_,
               lost_);
        }

    private:
        void configure(const nlohmann::json& config, const FunctionContext& context);

        std::string destination_;
        double rate_ = 0.0;
        bool non_credible_ = true;
        double from_ = 0.0;
        double to_ = std::numeric_limits<double>::infinity();
        std::vector<Listed> messages_;
        uint64_t next_ = 0;  // the rank of the next message
        uint64_t sent_ = 0;
        uint64_t reached_ = 0;
        uint64_t rejected_ = 0;
        uint64_t lost_ = 0;
};

}  // namespace ifm

SER20_REGISTER_TYPE(ifm::ForgedMessages);  // Necessary for polymorphic types
CHECK_SERIALIZABLE(ifm::ForgedMessages);

#endif  // IFM_FORGED_MESSAGES_H

/*
Copyright (c) 2026, RTE (https://www.rte-france.com)
See AUTHORS.md
SPDX-License-Identifier: MPL-2.0
This file is part of Twin-CR, a platform for real-time cyber-physical
co-simulation of power systems.
*/

#ifndef COMMAND_REPLY_H
#define COMMAND_REPLY_H

#include <nlohmann/json.hpp>

#include <cstdint>
#include <string>

/**
 * The reply to a command, as the interfaces that receive commands on NATS send it and log it (the Game Master and the
 * HMI topics): one rule for both.
 */
namespace command_reply {

struct Text {
    std::string sent;    // to the client
    std::string logged;  // what the log says of it at info level
};

/**
 * Text of a reply, for a NATS server that accepts messages of 'max_payload' bytes at most (0 or less: limit not
 * known). The reply is indented when that fits, else compact; a reply that does not fit either way would never reach
 * the client, so a refusal that says so is sent in its place.
 *
 * The log gets the same text, except for a reply that carries data (the states of elements, the characteristics of
 * a path): its status and its size. A client may ask for such a reply several times per second.
 */
inline Text textOf(const nlohmann::json& reply, int64_t max_payload) {
    Text text;
    text.sent = reply.dump(4);
    if (max_payload > 0 && text.sent.size() > static_cast<size_t>(max_payload)) {
        text.sent = reply.dump();
        if (text.sent.size() > static_cast<size_t>(max_payload)) {
            nlohmann::json refusal;
            refusal["status"] = "The reply takes " + std::to_string(text.sent.size()) + " bytes and the NATS server accepts messages of " +
                                std::to_string(max_payload) + " bytes at most: ask for fewer elements in one command";
            text.sent = refusal.dump(4);
            text.logged = text.sent;
            return text;
        }
    }
    const bool carries_data = reply.is_object() && reply.contains("reply") && reply["reply"].is_structured();
    if (carries_data) {
        const std::string status = reply.contains("status") ? reply["status"].dump() : "none";
        text.logged = "status " + status + " and " + std::to_string(text.sent.size()) + " bytes of data";
    } else {
        text.logged = text.sent;
    }
    return text;
}

}  // namespace command_reply

#endif // COMMAND_REPLY_H

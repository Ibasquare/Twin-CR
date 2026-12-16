/*
Copyright (c) 2025-2026, RTE (https://www.rte-france.com)
See AUTHORS.md
SPDX-License-Identifier: MPL-2.0
This file is part of Twin-CR, a platform for real-time cyber-physical
co-simulation of power systems.
*/

#ifndef GAME_MASTER_INTERFACE_H
#define GAME_MASTER_INTERFACE_H

#include "ClickHouseLogger.h"
#include "Information.h"
#include "ScenarioHandler.h"

#include <nats.h>

#include <cstdint>
#include <string>

/**
 * Class responsible for implementing the control signals sent from the Game Master
 */
class GameMasterInterface {
    public:
        GameMasterInterface(ScenarioHandler& scenario_handler, ClickHouseLogger& logger);

        ~GameMasterInterface();

        /**
         * Handle messages sent from the Game Master
         * Returns either
         * - "OK" if message was correctly handled
         * - A return string if requested in the original message (e.g. for the get_link_characteristics command)
         * - An error message (if handling failed)
         */
        std::string handleMessage(const natsMsg* nats_message);

        /**
         * Text of a reply, for a NATS server that accepts messages of 'max_payload' bytes at most (0 or less: limit
         * not known). The reply is indented when that fits, else compact; a reply that does not fit either way
         * would never reach the client, so a refusal that says so is sent in its place.
         */
        static std::string replyText(const nlohmann::json& reply, int64_t max_payload) {
            std::string text = reply.dump(4);
            if (max_payload <= 0 || text.size() <= static_cast<size_t>(max_payload)) return text;
            text = reply.dump();
            if (text.size() <= static_cast<size_t>(max_payload)) return text;
            nlohmann::json refusal;
            refusal["status"] = "The reply takes " + std::to_string(text.size()) + " bytes and the NATS server accepts messages of " +
                                std::to_string(max_payload) + " bytes at most: ask for fewer elements in one command";
            return refusal.dump(4);
        }

    private:
        void handleControl(const nlohmann::json::basic_json::value_type& j);

        ClickHouseLogger& logger_;
        ScenarioHandler& scenario_handler_;
        natsConnection* nats_connection_;
        natsSubscription* nats_subscription_;
};

#endif // GAME_MASTER_INTERFACE_H

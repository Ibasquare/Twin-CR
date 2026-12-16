/*
Copyright (c) 2026, RTE (https://www.rte-france.com)
See AUTHORS.md
SPDX-License-Identifier: MPL-2.0
This file is part of Twin-CR, a platform for real-time cyber-physical
co-simulation of power systems.
*/

/*
 * Commands of the information flow model through the real scenario handler (ScenarioHandlerHarness.h): from a
 * scenario file and as the Game Master sends them.
 */

#include "ScenarioHandlerHarness.h"

#include <gtest/gtest.h>

#include <string>
#include <vector>

using namespace scenario_handler_tests;

namespace {

bool contains(const std::string& text, const std::string& part) {
    return text.find(part) != std::string::npos;
}

}  // namespace

// --- The harness itself: commands that exist behave in it as in a session --------------------------------------------

TEST(ScenarioHandlerHarness, ACommandOfTheScenarioFileActsAtItsTime) {
    SessionDirectory directory;
    SessionOptions options;
    options.scenario_text = R"([
        {"t_start": 10, "command": "change_network_characteristics", "nodes": ["ARP_1"], "links": [],
         "drop_function": {"type": "pattern", "pattern": "failure", "duration": 5}}
    ])";
    Session session(directory, options);
    session.sendMeasurements("substation_1", 5.5, 20, 1.0);  // through ARP_1
    session.sendMeasurements("substation_3", 5.5, 20, 1.0);  // through ARP_2
    session.run(30);

    std::vector<double> lost;
    for (int index = 0; index < 15; index++) {
        const std::string id = "substation_1#" + std::to_string(index);
        bool received = false;
        for (const auto& reception : session.receptions()) received = received || reception.id == id;
        if (!received) lost.push_back(5.5 + index);
    }
    EXPECT_EQ(lost, (std::vector<double>{10.5, 11.5, 12.5, 13.5, 14.5}));
    EXPECT_EQ(session.receptionsOf("substation_3").size(), 15u);
}

TEST(ScenarioHandlerHarness, ALiveCommandIsAnsweredAndARefusalIsItsStatus) {
    SessionDirectory directory;
    Session session(directory, SessionOptions{});
    session.run(3);

    const json reply = session.sendLive({{"command", "get_link_characteristics"}, {"link", {{"from", "ARP_1"}, {"to", "SCADA"}}}});
    EXPECT_EQ(reply.at("status"), "OK");
    EXPECT_EQ(reply.at("reply").at("delay_function").at("type"), "queue");

    const json refused = session.sendLive({{"command", "get_node_characteristics"}, {"node", "nowhere"}});
    EXPECT_EQ(refused.at("status"), "nowhere does not exist");

    const json no_simulator = session.sendLive({{"command", "iidm_command"}, {"iidm_id", "LINE"}, {"attribute", "state"}, {"value", 1}});
    EXPECT_TRUE(contains(no_simulator.at("status"), "the session has none")) << no_simulator.dump();
}

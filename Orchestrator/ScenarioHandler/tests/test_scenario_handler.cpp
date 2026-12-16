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

#include "FunctionRegistry.h"
#include "GameMasterInterface.h"
#include "NetworkGenerator.h"
#include "ScenarioHandlerHarness.h"
#include "TestDoubles.h"

#include <gtest/gtest.h>

#include <filesystem>
#include <fstream>
#include <initializer_list>
#include <iterator>
#include <string>
#include <utility>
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

// --- State commands ---------------------------------------------------------------------------------------------------

namespace {

json nodeStateRequest(const std::string& node) {
    return {{"command", "get_node_state"}, {"node", node}};
}

json linkStateRequest(const std::string& from, const std::string& to) {
    return {{"command", "get_link_state"}, {"link", {{"from", from}, {"to", to}}}};
}

json linkBetween(const std::string& from, const std::string& to) {
    return {{"from", from}, {"to", to}};
}

}  // namespace

TEST(StateCommands, NodeStateIsTheStateOfTheModelAtTheTimeOfTheReply) {
    SessionDirectory directory;
    SessionOptions options;
    options.scenario_text = R"([
        {"t_start": 10, "command": "change_network_characteristics", "nodes": ["ARP_1"], "links": [],
         "drop_function": {"type": "pattern", "pattern": "failure", "duration": 5}}
    ])";
    Session session(directory, options);
    session.sendMeasurements("substation_1", 0.5, 30, 1.0);

    session.run(12);
    const json during = session.sendLive(nodeStateRequest("ARP_1"));
    ASSERT_EQ(during.at("status"), "OK") << during.dump();
    EXPECT_EQ(during.at("reply").at("time"), session.now());
    EXPECT_EQ(during.at("reply").at("state"), session.model().getNodeState("ARP_1"));
    EXPECT_EQ(during.at("reply").at("state").at("available"), false);
    EXPECT_TRUE(during.at("reply").at("state").contains("drop_function"));

    session.run(20);
    const json after = session.sendLive(nodeStateRequest("ARP_1"));
    ASSERT_EQ(after.at("status"), "OK") << after.dump();
    EXPECT_EQ(after.at("reply").at("state").at("available"), true);
    EXPECT_GT(after.at("reply").at("time").get<double>(), during.at("reply").at("time").get<double>());
}

TEST(StateCommands, LinkStateShowsWhatTheQueueOfTheLinkDid) {
    SessionDirectory directory;
    Session session(directory, SessionOptions{});
    session.sendMeasurements("substation_1", 0.5, 8, 1.0);  // 8 messages
    session.run(10);

    const json reply = session.sendLive(linkStateRequest("substation_1", "ARP_1"));
    ASSERT_EQ(reply.at("status"), "OK") << reply.dump();
    const json& state = reply.at("reply").at("state");
    EXPECT_EQ(state, session.model().getLinkState("substation_1", "ARP_1"));
    EXPECT_EQ(state.at("available"), true);
    EXPECT_EQ(state.at("delay_function").at("served"), 8);
    EXPECT_EQ(state.at("delay_function").at("dropped"), 0);

    // The link has a direction: nothing went the other way
    const json reverse = session.sendLive(linkStateRequest("ARP_1", "substation_1"));
    ASSERT_EQ(reverse.at("status"), "OK") << reverse.dump();
    EXPECT_FALSE(reverse.at("reply").at("state").contains("delay_function"));
}

TEST(StateCommands, LinkStateFollowsAFloodSentLive) {
    SessionDirectory directory;
    Session session(directory, SessionOptions{});
    session.sendMeasurements("substation_1", 0.5, 40, 0.5);
    session.run(10);
    const json flood = session.sendLive({{"command", "change_network_characteristics"}, {"nodes", json::array()}, {"links", json::array({linkBetween("ARP_1", "SCADA")})},
                                         {"delay_function", {{"type", "pattern"}, {"pattern", "ddos"}, {"intensity", 1.5}, {"ramp", 1}, {"duration", 10}}}});
    ASSERT_EQ(flood.at("status"), "OK") << flood.dump();
    session.run(18);
    const json during = session.sendLive(linkStateRequest("ARP_1", "SCADA"));
    ASSERT_EQ(during.at("status"), "OK") << during.dump();
    const json& queue = during.at("reply").at("state").at("delay_function");
    EXPECT_EQ(queue.at("live_changes"), 1);
    EXPECT_GT(queue.at("background_backlog_seconds").get<double>(), 0.0);
}

TEST(StateCommands, NetworkStateReturnsEveryElementAskedInTheOrderAsked) {
    SessionDirectory directory;
    Session session(directory, SessionOptions{});
    session.sendMeasurements("substation_3", 0.5, 5, 1.0);
    session.run(10);

    const json reply = session.sendLive({{"command", "get_network_state"},
                                         {"nodes", json::array({"SCADA", "ARP_2", "SCADA"})},
                                         {"links", json::array({linkBetween("substation_3", "ARP_2"), linkBetween("ARP_2", "SCADA")})}});
    ASSERT_EQ(reply.at("status"), "OK") << reply.dump();
    const json& body = reply.at("reply");
    EXPECT_EQ(body.at("time"), session.now());
    ASSERT_EQ(body.at("nodes").size(), 3u);
    ASSERT_EQ(body.at("links").size(), 2u);
    EXPECT_EQ(body.at("nodes")[0].at("node"), "SCADA");
    EXPECT_EQ(body.at("nodes")[1].at("node"), "ARP_2");
    EXPECT_EQ(body.at("nodes")[2].at("node"), "SCADA");  // listed twice, returned twice
    EXPECT_EQ(body.at("nodes")[1].at("state"), session.model().getNodeState("ARP_2"));
    EXPECT_EQ(body.at("links")[0].at("link"), linkBetween("substation_3", "ARP_2"));
    EXPECT_EQ(body.at("links")[0].at("state"), session.model().getLinkState("substation_3", "ARP_2"));
    EXPECT_EQ(body.at("links")[0].at("state").at("delay_function").at("served"), 5);
    EXPECT_EQ(body.at("links")[1].at("link"), linkBetween("ARP_2", "SCADA"));

    // One list is enough
    const json nodes_only = session.sendLive({{"command", "get_network_state"}, {"nodes", json::array({"ARP_1"})}});
    ASSERT_EQ(nodes_only.at("status"), "OK") << nodes_only.dump();
    EXPECT_EQ(nodes_only.at("reply").at("nodes").size(), 1u);
    EXPECT_EQ(nodes_only.at("reply").at("links").size(), 0u);
}

TEST(StateCommands, AnElementThatDoesNotExistIsRefusedByName) {
    SessionDirectory directory;
    Session session(directory, SessionOptions{});

    EXPECT_EQ(session.sendLive(nodeStateRequest("nowhere")).at("status"), "nowhere does not exist");
    EXPECT_EQ(session.sendLive(linkStateRequest("ARP_1", "ARP_2")).at("status"), "No link from ARP_1 to ARP_2 exists");
    EXPECT_EQ(session.sendLive(linkStateRequest("ARP_1", "nowhere")).at("status"), "nowhere does not exist");

    const json reply = session.sendLive({{"command", "get_network_state"}, {"nodes", json::array({"ARP_1", "nowhere"})}, {"links", json::array({linkBetween("ARP_1", "SCADA")})}});
    EXPECT_EQ(reply.at("status"), "Command 'get_network_state', nodes[1]: nowhere does not exist");
    EXPECT_FALSE(reply.contains("reply"));
    const json no_link = session.sendLive({{"command", "get_network_state"}, {"links", json::array({linkBetween("ARP_1", "SCADA"), linkBetween("SCADA", "substation_1")})}});
    EXPECT_EQ(no_link.at("status"), "Command 'get_network_state', links[1]: No link from SCADA to substation_1 exists");
}

TEST(StateCommands, AWrongRequestIsRefusedWithWhatToWrite) {
    SessionDirectory directory;
    Session session(directory, SessionOptions{});
    auto status = [&session](const json& command) { return session.sendLive(command).at("status").get<std::string>(); };

    EXPECT_EQ(status({{"command", "get_node_state"}}),
              "Command 'get_node_state': give the name of the node, e.g. {\"command\": \"get_node_state\", \"node\": \"ARP_1\"}");
    EXPECT_EQ(status({{"command", "get_node_state"}, {"node", 3}}),
              "Command 'get_node_state': give the name of the node, e.g. {\"command\": \"get_node_state\", \"node\": \"ARP_1\"}");
    EXPECT_EQ(status({{"command", "get_node_state"}, {"node", "ARP_1"}, {"nodes", json::array({"ARP_2"})}}),
              "Command 'get_node_state': unknown key 'nodes' (command, node); several elements are asked with get_network_state");
    EXPECT_EQ(status({{"command", "get_node_state"}, {"node", "ARP_1"}, {"t_start", 30}}),
              "Command 'get_node_state': unknown key 't_start' (command, node); a state is read when the command arrives");
    EXPECT_EQ(status({{"command", "get_link_state"}, {"link", {{"from", "ARP_1"}}}}),
              "Command 'get_link_state': give the link as {\"from\": <node>, \"to\": <node>}, e.g. {\"command\": \"get_link_state\", \"link\": {\"from\": \"ARP_1\", \"to\": \"SCADA\"}}");
    EXPECT_EQ(status({{"command", "get_link_state"}, {"from", "ARP_1"}, {"to", "SCADA"}}),
              "Command 'get_link_state': unknown key 'from' (command, link)");
    EXPECT_EQ(status({{"command", "get_network_state"}}),
              "Command 'get_network_state': give the elements in 'nodes' (names) and 'links' ({\"from\": <node>, \"to\": <node>}), at most " +
                  std::to_string(ScenarioHandler::kMaxStateElements) + " in one command");
    EXPECT_EQ(status({{"command", "get_network_state"}, {"nodes", json::array()}, {"links", json::array()}}),
              "Command 'get_network_state': give the elements in 'nodes' (names) and 'links' ({\"from\": <node>, \"to\": <node>}), at most " +
                  std::to_string(ScenarioHandler::kMaxStateElements) + " in one command");
    EXPECT_EQ(status({{"command", "get_network_state"}, {"nodes", "ARP_1"}}),
              "Command 'get_network_state': 'nodes' must be a list of node names");
    EXPECT_EQ(status({{"command", "get_network_state"}, {"nodes", json::array({"ARP_1", 2})}}),
              "Command 'get_network_state', nodes[1]: a node is given by its name");
    EXPECT_EQ(status({{"command", "get_network_state"}, {"links", json::array({"ARP_1"})}}),
              "Command 'get_network_state', links[0]: a link is given as {\"from\": <node>, \"to\": <node>}");
    EXPECT_EQ(status({{"command", "get_network_state"}, {"nodes", json::array({"ARP_1"})}, {"node", "ARP_2"}}),
              "Command 'get_network_state': unknown key 'node' (command, nodes, links)");
}

TEST(StateCommands, ARequestForMoreElementsThanTheLimitIsRefused) {
    SessionDirectory directory;
    Session session(directory, SessionOptions{});
    json nodes = json::array();
    for (size_t i = 0; i < ScenarioHandler::kMaxStateElements; i++) nodes.push_back("ARP_1");

    const json at_the_limit = session.sendLive({{"command", "get_network_state"}, {"nodes", nodes}});
    ASSERT_EQ(at_the_limit.at("status"), "OK");
    EXPECT_EQ(at_the_limit.at("reply").at("nodes").size(), ScenarioHandler::kMaxStateElements);

    const json above = session.sendLive({{"command", "get_network_state"}, {"nodes", nodes}, {"links", json::array({linkBetween("ARP_1", "SCADA")})}});
    const std::string limit = std::to_string(ScenarioHandler::kMaxStateElements);
    EXPECT_EQ(above.at("status"), "Command 'get_network_state': " + std::to_string(ScenarioHandler::kMaxStateElements + 1) +
                                      " elements asked, at most " + limit + " in one command: send several commands of at most " + limit + " elements");
    EXPECT_FALSE(above.contains("reply"));
}

TEST(StateCommands, TheCheckOfARequestReadsNoState) {
    // The interfaces check a command, then execute it: the states are read once, by the execution
    SessionDirectory directory;
    Session session(directory, SessionOptions{});
    for (const json& command : {nodeStateRequest("ARP_1"), linkStateRequest("ARP_1", "SCADA"),
                                json{{"command", "get_network_state"}, {"nodes", json::array({"ARP_1"})}},
                                nodeStateRequest("nowhere"), linkStateRequest("ARP_1", "nowhere"),
                                json{{"command", "get_network_state"}, {"nodes", json::array({"nowhere"})}}}) {
        const json checked = session.handler().applyScenario(command, Mode::Validate);
        EXPECT_EQ(checked.at("status"), "OK") << command.dump();
        EXPECT_FALSE(checked.contains("reply")) << command.dump();
    }
}

TEST(StateCommands, ReadingStatesChangesNoDelivery) {
    auto deliveries = [](bool with_requests) {
        SessionDirectory directory;
        SessionOptions options;
        options.scenario_text = R"([
            {"t_start": 10, "command": "change_network_characteristics", "nodes": [], "links": [{"from": "ARP_1", "to": "SCADA"}],
             "delay_function": {"type": "pattern", "pattern": "ddos", "intensity": 1.5, "ramp": 2, "duration": 10},
             "drop_function": {"type": "pattern", "pattern": "packet_loss", "rate": 0.3, "duration": 10}}
        ])";
        Session session(directory, options);
        for (const char* source : {"substation_1", "substation_2", "substation_3"}) session.sendMeasurements(source, 0.25, 30, 0.25);
        for (double time = 1; time <= 31; time += 1) {
            session.run(time);
            if (!with_requests) continue;
            EXPECT_EQ(session.sendLive({{"command", "get_network_state"}, {"nodes", json::array({"ARP_1", "SCADA"})},
                                        {"links", json::array({linkBetween("ARP_1", "SCADA"), linkBetween("substation_1", "ARP_1")})}}).at("status"), "OK");
            EXPECT_EQ(session.sendLive(linkStateRequest("ARP_1", "SCADA")).at("status"), "OK");
            EXPECT_EQ(session.sendLive(nodeStateRequest("ARP_1")).at("status"), "OK");
        }
        return session.receptions();
    };
    const auto without = deliveries(false);
    const auto with = deliveries(true);
    EXPECT_GT(without.size(), 200u);
    EXPECT_LT(without.size(), 360u);  // the loss pattern acted
    EXPECT_EQ(with, without);
}

TEST(StateCommands, TheLargestCommandOnANationalNetworkFitsOneMessage) {
    // 6000 substations; every link carries a queue, a loss process and two integrity functions
    SessionDirectory directory;
    SessionOptions options;
    options.cyber_config = nationalNetwork(6000, 60, true);
    Session session(directory, options);
    for (int s = 0; s < 6000; s++) session.sendMeasurement("substation_" + std::to_string(s), "substation_" + std::to_string(s) + "_U_value", 0.5);
    session.run(3);

    json links = json::array();
    for (size_t s = 0; s < ScenarioHandler::kMaxStateElements; s++) links.push_back(linkBetween("substation_" + std::to_string(s), "ARP_" + std::to_string(s % 60)));
    const json reply = session.sendLive({{"command", "get_network_state"}, {"links", links}});
    ASSERT_EQ(reply.at("status"), "OK");
    ASSERT_EQ(reply.at("reply").at("links").size(), ScenarioHandler::kMaxStateElements);
    const json& state = reply.at("reply").at("links")[0].at("state");
    EXPECT_EQ(state.at("delay_function").at("served"), 1);
    EXPECT_TRUE(state.contains("drop_function"));
    EXPECT_EQ(state.at("corruption_functions").size(), 2u);

    const size_t nats_default_payload = 1024 * 1024;
    EXPECT_LT(reply.dump(4).size(), nats_default_payload);  // as the Game Master interface writes it
    EXPECT_LT(reply.dump().size(), nats_default_payload / 3);
}

// --- Live commands: checked when they arrive, as before -------------------------------------------------------------------

TEST(LiveCommands, AWrongCommandIsRefusedWhenItArrivesAndChangesNothing) {
    SessionDirectory directory;
    Session session(directory, SessionOptions{});
    session.run(3);
    const json before = session.model().getLinkConfig("ARP_1", "SCADA");
    // The removal of the delay function is valid, the drop function is not: nothing is applied, now or later
    const json refused = session.sendLive({{"command", "change_network_characteristics"}, {"t_start", 20}, {"nodes", json::array()},
                                           {"links", json::array({linkBetween("ARP_1", "SCADA")})},
                                           {"delay_function", json::object()}, {"drop_function", {{"type", "randm"}}}});
    EXPECT_NE(refused.at("status"), "OK");
    EXPECT_EQ(session.model().getLinkConfig("ARP_1", "SCADA"), before);
    session.run(30);
    EXPECT_EQ(session.model().getLinkConfig("ARP_1", "SCADA"), before);
}

TEST(LiveCommands, ARemovalSentForLaterWaitsForItsTime) {
    SessionDirectory directory;
    Session session(directory, SessionOptions{});
    session.run(3);
    const json accepted = session.sendLive({{"command", "change_network_characteristics"}, {"t_start", 20}, {"nodes", json::array()},
                                            {"links", json::array({linkBetween("ARP_1", "SCADA")})}, {"delay_function", json::object()}});
    ASSERT_EQ(accepted.at("status"), "OK");
    session.run(10);
    EXPECT_EQ(session.model().getLinkConfig("ARP_1", "SCADA").at("delay_function").at("type"), "queue");
    session.run(25);
    EXPECT_TRUE(session.model().getLinkConfig("ARP_1", "SCADA").at("delay_function").empty());
}

// --- Reply of the Game Master interface --------------------------------------------------------------------------------

TEST(GameMasterReply, IsWrittenIndentedWhenItFitsTheLargestMessageOfTheServer) {
    const json reply = {{"status", "OK"}, {"reply", {{"time", 12.5}, {"state", {{"available", true}}}}}};
    EXPECT_EQ(GameMasterInterface::replyText(reply, 1024 * 1024), reply.dump(4));
    EXPECT_EQ(GameMasterInterface::replyText(reply, static_cast<int64_t>(reply.dump(4).size())), reply.dump(4));
    // A connection that does not know the limit of its server: as before
    EXPECT_EQ(GameMasterInterface::replyText(reply, 0), reply.dump(4));
    EXPECT_EQ(GameMasterInterface::replyText(reply, -1), reply.dump(4));
}

TEST(GameMasterReply, IsWrittenCompactWhenTheIndentedTextDoesNotFit) {
    json nodes = json::array();
    for (int i = 0; i < 100; i++) nodes.push_back({{"node", "substation_" + std::to_string(i)}, {"state", {{"available", true}}}});
    const json reply = {{"status", "OK"}, {"reply", {{"time", 12.5}, {"nodes", nodes}, {"links", json::array()}}}};
    const int64_t limit = static_cast<int64_t>(reply.dump(4).size()) - 1;
    ASSERT_LT(static_cast<int64_t>(reply.dump().size()), limit);
    const std::string text = GameMasterInterface::replyText(reply, limit);
    EXPECT_EQ(text, reply.dump());
    EXPECT_EQ(json::parse(text), reply);  // the same reply
}

TEST(GameMasterReply, IsARefusalWhenEvenTheCompactTextDoesNotFit) {
    json nodes = json::array();
    for (int i = 0; i < 100; i++) nodes.push_back({{"node", "substation_" + std::to_string(i)}, {"state", {{"available", true}}}});
    const json reply = {{"status", "OK"}, {"reply", {{"time", 12.5}, {"nodes", nodes}, {"links", json::array()}}}};
    const int64_t limit = static_cast<int64_t>(reply.dump().size()) - 1;
    const json refusal = json::parse(GameMasterInterface::replyText(reply, limit));
    EXPECT_EQ(refusal.at("status"), "The reply takes " + std::to_string(reply.dump().size()) + " bytes and the NATS server accepts messages of " +
                                        std::to_string(limit) + " bytes at most: ask for fewer elements in one command");
    EXPECT_FALSE(refusal.contains("reply"));
}

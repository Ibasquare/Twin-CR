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

// --- Scenario file checked when it is loaded ----------------------------------------------------------------------------

namespace {

/** What loading a scenario file answers: empty when it loads, else the message of the refusal. */
std::string refusalAtLoad(const std::string& scenario_text, const json& cyber_config = smallNetwork(), const std::string& control_centre = "SCADA") {
    SessionDirectory directory;
    SessionOptions options;
    options.scenario_text = scenario_text;
    options.cyber_config = cyber_config;
    options.control_centre = control_centre;
    try {
        Session session(directory, options);
    } catch (const std::invalid_argument& e) {
        // The directory has a random name: the message is compared without it
        std::string message = e.what();
        const std::string path = (directory.path() / "scenarios.json").string();
        const size_t at = message.find(path);
        if (at != std::string::npos) message.replace(at, path.size(), "<file>");
        return message;
    }
    return "";
}

const char* const kValidCommand = R"({"t_start": 10, "command": "change_network_characteristics", "nodes": ["ARP_1"], "links": [],
                                      "drop_function": {"type": "pattern", "pattern": "failure", "duration": 5}})";

std::string fileOf(std::initializer_list<std::string> commands) {
    std::string text = "[";
    for (const auto& command : commands) text += (text.size() > 1 ? ",\n" : "\n") + command;
    return text + "\n]";
}

}  // namespace

TEST(ScenarioFile, AWrongPatternParameterIsRefusedAtLoadWithThePlaceOfTheCommand) {
    const std::string file = fileOf({kValidCommand, kValidCommand,
        R"({"t_start": 60, "command": "change_network_characteristics", "nodes": [], "links": [{"from": "ARP_2", "to": "SCADA"}],
            "delay_function": {"type": "pattern", "pattern": "ddos", "intensty": 2, "duration": 20}})",
        kValidCommand});
    EXPECT_EQ(refusalAtLoad(file),
              "Scenario file <file>: command 3 of 4 (\"change_network_characteristics\", t_start 60) is refused for link 'ARP_2' to 'SCADA': "
              "Pattern 'ddos': unknown parameter 'intensty' (delay, duration, intensity, ramp, recovery)");
}

TEST(ScenarioFile, AWrongFunctionIsRefusedAtLoadWithTheMessageOfItsCheck) {
    // Drop function of an unknown type: the registry lists the types
    std::string refusal = refusalAtLoad(fileOf({
        R"({"t_start": 30, "command": "change_network_characteristics", "nodes": ["ARP_1"], "links": [],
            "drop_function": {"type": "randm", "value": 0.2}})"}));
    EXPECT_TRUE(contains(refusal, "Scenario file <file>: command 1 of 1 (\"change_network_characteristics\", t_start 30) is refused for node 'ARP_1': ")) << refusal;
    EXPECT_TRUE(contains(refusal, "randm")) << refusal;
    EXPECT_TRUE(contains(refusal, "gilbert_elliott")) << refusal;  // the available types

    // Delay function with a wrong value
    refusal = refusalAtLoad(fileOf({kValidCommand,
        R"({"t_start": 30, "command": "change_network_characteristics", "nodes": [], "links": [{"from": "ARP_1", "to": "SCADA"}],
            "delay_function": {"type": "queue", "link_rate_bps": -5}})"}));
    EXPECT_EQ(refusal, "Scenario file <file>: command 2 of 2 (\"change_network_characteristics\", t_start 30) is refused for link 'ARP_1' to 'SCADA': "
                       "Delay function 'queue': 'link_rate_bps' must be positive");

    // Corruption function with a wrong key, second of its list
    refusal = refusalAtLoad(fileOf({
        R"({"t_start": 30, "command": "change_network_characteristics", "nodes": ["substation_1"], "links": [],
            "corruption_functions": [{"type": "drift", "rate": 0.002, "signals": ["A"]},
                                     {"type": "frozen", "signals": ["B"], "duraton": 60}]})"}));
    EXPECT_TRUE(contains(refusal, "command 1 of 1 (\"change_network_characteristics\", t_start 30) is refused for node 'substation_1': ")) << refusal;
    EXPECT_TRUE(contains(refusal, "duraton")) << refusal;

    // A drop pattern with a wrong parameter
    refusal = refusalAtLoad(fileOf({
        R"({"t_start": 30, "command": "change_network_characteristics", "nodes": ["ARP_1"], "links": [],
            "drop_function": {"type": "pattern", "pattern": "packet_loss"}})"}));
    EXPECT_TRUE(contains(refusal, "is refused for node 'ARP_1': Pattern 'packet_loss'")) << refusal;
}

TEST(ScenarioFile, AnElementThatDoesNotExistIsRefusedAtLoad) {
    EXPECT_EQ(refusalAtLoad(fileOf({kValidCommand,
                  R"({"t_start": 500, "command": "change_network_characteristics", "nodes": ["ARP_1", "ARP_7"], "links": [],
                      "drop_function": {"type": "random", "value": 0.1}})"})),
              "Scenario file <file>: command 2 of 2 (\"change_network_characteristics\", t_start 500) is refused for node 'ARP_7': ARP_7 does not exist");
    EXPECT_EQ(refusalAtLoad(fileOf({
                  R"({"t_start": 500, "command": "change_network_characteristics", "nodes": [], "links": [{"from": "SCADA", "to": "substation_1"}],
                      "drop_function": {"type": "random", "value": 0.1}})"})),
              "Scenario file <file>: command 1 of 1 (\"change_network_characteristics\", t_start 500) is refused for link 'SCADA' to 'substation_1': "
              "No link from SCADA to substation_1 exists");
}

TEST(ScenarioFile, AMalformedCommandIsRefusedAtLoad) {
    // A link without its end: found when the command was applied before
    std::string refusal = refusalAtLoad(fileOf({kValidCommand,
        R"({"t_start": 40, "command": "change_network_characteristics", "nodes": [], "links": [{"from": "ARP_1"}],
            "drop_function": {"type": "random", "value": 0.1}})"}));
    EXPECT_EQ(refusal, "Scenario file <file>: command 2 of 2 (\"change_network_characteristics\", t_start 40) is refused: "
                       "links[0]: a link is given as {\"from\": <node>, \"to\": <node>}");
    refusal = refusalAtLoad(fileOf({
        R"({"t_start": 40, "command": "change_network_characteristics", "nodes": ["ARP_1", 7], "links": [],
            "drop_function": {"type": "random", "value": 0.1}})"}));
    EXPECT_EQ(refusal, "Scenario file <file>: command 1 of 1 (\"change_network_characteristics\", t_start 40) is refused: "
                       "nodes[1]: a node is given by its name");
    // Commands that were already refused at load keep their message and gain their place
    refusal = refusalAtLoad(fileOf({kValidCommand, R"({"t_start": 40, "command": "change_network_caracteristics"})"}));
    EXPECT_EQ(refusal, "Scenario file <file>: command 2 of 2 (\"change_network_caracteristics\", t_start 40) is refused: "
                       "Unknown scenario type: change_network_caracteristics");
    refusal = refusalAtLoad(fileOf({kValidCommand, R"("pause")"}));
    EXPECT_TRUE(contains(refusal, "Scenario file <file>: command 2 of 2 is refused: ")) << refusal;
    refusal = refusalAtLoad(fileOf({R"({"t_start": "soon", "command": "pause"})"}));
    EXPECT_TRUE(contains(refusal, "Scenario file <file>: command 1 of 1 (\"pause\") is refused: ")) << refusal;
}

TEST(ScenarioFile, APatternIsCheckedAgainstTheElementUnlessTheFileChangesItsDelayFunctionBefore) {
    // substation_1 has no delay function: a delay pattern there can never be applied
    const std::string pattern_on_a_node = R"({"t_start": 60, "command": "change_network_characteristics", "nodes": ["substation_1"], "links": [],
        "delay_function": {"type": "pattern", "pattern": "latency", "extra_delay": 0.2, "duration": 20}})";
    EXPECT_EQ(refusalAtLoad(fileOf({pattern_on_a_node})),
              "Scenario file <file>: command 1 of 1 (\"change_network_characteristics\", t_start 60) is refused for node 'substation_1': "
              "Pattern 'latency' needs an element with a \"queue\" delay function");
    // A queue updated where there is none
    EXPECT_EQ(refusalAtLoad(fileOf({R"({"t_start": 60, "command": "change_network_characteristics", "nodes": ["substation_1"], "links": [],
                  "delay_function": {"type": "queue", "update": true, "propagation_delay": 0.3}})"})),
              "Scenario file <file>: command 1 of 1 (\"change_network_characteristics\", t_start 60) is refused for node 'substation_1': "
              "Delay function 'queue': \"update\": true needs an existing queue on the element; give the full description");

    // The same pattern after a command that gives the node a queue, written later in the file but applied before:
    // the file is valid, and the pattern acts
    const std::string queue_before = R"({"t_start": 20, "command": "change_network_characteristics", "nodes": ["substation_1"], "links": [],
        "delay_function": {"type": "queue", "service_time": {"type": "fixed", "value": 0.001}}})";
    SessionDirectory directory;
    SessionOptions options;
    options.scenario_text = fileOf({pattern_on_a_node, queue_before});
    Session session(directory, options);
    session.sendMeasurement("substation_1", "before", 50.5);
    session.sendMeasurement("substation_1", "during", 70.5);
    session.run(100);
    ASSERT_EQ(session.receptions().size(), 2u);
    const double before = session.receptions()[0].time_received - session.receptions()[0].time_sent;
    const double during = session.receptions()[1].time_received - session.receptions()[1].time_sent;
    EXPECT_NEAR(during - before, 0.2, 1e-9);

    // In the order of the times the pattern comes first: there is no queue yet
    const std::string queue_after = R"({"t_start": 80, "command": "change_network_characteristics", "nodes": ["substation_1"], "links": [],
        "delay_function": {"type": "queue", "service_time": {"type": "fixed", "value": 0.001}}})";
    const std::string refusal = refusalAtLoad(fileOf({queue_after, pattern_on_a_node}));
    EXPECT_TRUE(contains(refusal, "command 2 of 2")) << refusal;

    // A link that has a queue, which the file removes before the pattern
    const std::string removal = R"({"t_start": 20, "command": "change_network_characteristics", "nodes": [],
        "links": [{"from": "ARP_1", "to": "SCADA"}], "delay_function": {}})";
    const std::string pattern_on_the_link = R"({"t_start": 30, "command": "change_network_characteristics", "nodes": [],
        "links": [{"from": "ARP_1", "to": "SCADA"}], "delay_function": {"type": "pattern", "pattern": "latency", "extra_delay": 0.2}})";
    EXPECT_EQ(refusalAtLoad(fileOf({pattern_on_the_link})), "");
    EXPECT_EQ(refusalAtLoad(fileOf({removal, pattern_on_the_link})),
              "Scenario file <file>: command 2 of 2 (\"change_network_characteristics\", t_start 30) is refused for link 'ARP_1' to 'SCADA': "
              "Pattern 'latency' needs an element with a \"queue\" delay function");
}

TEST(ScenarioFile, ARemovalWrittenInTheFileWaitsForItsTime) {
    SessionDirectory directory;
    SessionOptions options;
    options.scenario_text = fileOf({R"({"t_start": 50, "command": "change_network_characteristics", "nodes": [],
        "links": [{"from": "ARP_1", "to": "SCADA"}], "delay_function": {}, "drop_function": {}, "corruption_functions": []})"});
    Session session(directory, options);
    session.run(40);
    EXPECT_EQ(session.model().getLinkConfig("ARP_1", "SCADA").at("delay_function").at("type"), "queue");
    session.run(60);
    EXPECT_TRUE(session.model().getLinkConfig("ARP_1", "SCADA").at("delay_function").empty());
}

TEST(ScenarioFile, ACheckThatDependsOnTheTimeOfApplicationStaysThere) {
    // A window that is over when its command is applied: the function is put in place and stays inactive, as before
    SessionDirectory directory;
    SessionOptions options;
    options.scenario_text = fileOf({R"({"t_start": 30, "command": "change_network_characteristics", "nodes": ["substation_1"], "links": [],
        "corruption_functions": [{"type": "frozen", "signals": ["A"], "start": 5, "duration": 10}]})"});
    Session session(directory, options);
    session.run(40);
    const json state = session.model().getNodeState("substation_1");
    ASSERT_TRUE(state.contains("corruption_functions")) << state.dump();
    EXPECT_EQ(state.at("corruption_functions")[0].at("active"), false);
    EXPECT_EQ(state.at("corruption_functions")[0].at("to"), 15.0);
}

TEST(ScenarioFile, ACommandThatTheHandlerIgnoredInPartStillLoads) {
    // Functions nested under a key that the command does not have were ignored, and are: the file loads, with a warning
    SessionDirectory directory;
    SessionOptions options;
    options.scenario_text = fileOf({R"({"t_start": 5, "command": "change_network_characteristics", "nodes": ["substation_2"], "links": [],
        "comment": "kept for later", "characteristics": {"drop_function": {"type": "random", "value": 1.0}}})"});
    Session session(directory, options);
    session.sendMeasurement("substation_2", "after", 10.5);
    session.run(20);
    EXPECT_EQ(session.receptions().size(), 1u);
    EXPECT_TRUE(session.model().getNodeConfig("substation_2").at("drop_function").empty());
}

TEST(ScenarioFile, ACommandThatDoesNothingStillLoads) {
    // The handler answers a resume at a future time with an error and does nothing: the file loaded, and loads
    EXPECT_EQ(refusalAtLoad(fileOf({R"({"t_start": 50, "command": "resume"})", kValidCommand})), "");
}

TEST(ScenarioFile, ACommandBeforeTheStartOfASessionRestartedFromADumpIsNotChecked) {
    // It is not applied either. A wrong command after the start is refused as in a session that starts at 0.
    forgetDumps();
    SessionDirectory directory;
    SessionOptions options;
    options.dump_period = 20;
    {
        Session first(directory, options);
        first.run(45);
    }
    const std::string wrong = R"("command": "change_network_characteristics", "nodes": ["ARP_7"], "links": [],
                                 "drop_function": {"type": "random", "value": 0.1}})";
    options.scenario_text = fileOf({R"({"t_start": 30, )" + wrong, kValidCommand});
    EXPECT_NO_THROW(Session(directory, options, 40.0));
    options.scenario_text = fileOf({R"({"t_start": 60, )" + wrong, kValidCommand});
    try {
        Session restarted(directory, options, 40.0);
        ADD_FAILURE() << "the file loaded";
    } catch (const std::invalid_argument& e) {
        EXPECT_TRUE(contains(e.what(), "command 1 of 2 (\"change_network_characteristics\", t_start 60) is refused for node 'ARP_7': ARP_7 does not exist")) << e.what();
    }
    forgetDumps();
}

TEST(ScenarioFile, AChangeOfADelayFunctionThatCannotBeRebuiltIsLeftToItsTime) {
    // The check follows the delay function of an element on a copy built from its description. A function that
    // refuses to be built twice has no copy: what the file gives that element is checked only if it needs no function
    // in place.
    static int built = 0;
    built = 0;
    ifm::DelayFunctionRegistry::get().add("built_once", [](const json& config, const ifm::FunctionContext& context) -> std::shared_ptr<DelayFunction> {
        if (++built > 1) throw std::invalid_argument("built_once is built once");
        return ifm::DelayFunctionRegistry::get().create({{"type", "fixed"}, {"delay", config.value("value", 0.0)}}, context);
    }, "test");
    json network = smallNetwork();
    network["nodes_characteristics"] = json::array({{{"node", "substation_1"}, {"delay_function", {{"type", "built_once"}, {"value", 0.01}}}}});
    const std::string pattern = R"({"t_start": 60, "command": "change_network_characteristics", "nodes": ["substation_1"], "links": [],
        "delay_function": {"type": "pattern", "pattern": "latency", "extra_delay": 0.2, "duration": 20}})";
    const std::string wrong_queue = R"({"t_start": 70, "command": "change_network_characteristics", "nodes": ["substation_1"], "links": [],
        "delay_function": {"type": "queue", "link_rate_bps": -5}})";
    const std::string queue = R"({"t_start": 70, "command": "change_network_characteristics", "nodes": ["substation_1"], "links": [],
        "delay_function": {"type": "queue", "service_time": {"type": "fixed", "value": 0.001}}})";
    const std::string wrong_pattern = R"({"t_start": 80, "command": "change_network_characteristics", "nodes": ["substation_1"], "links": [],
        "delay_function": {"type": "pattern", "pattern": "latency", "extra_dely": 0.2}})";
    built = 0;
    EXPECT_EQ(refusalAtLoad(fileOf({pattern}), network), "");
    EXPECT_EQ(built, 2);  // the element, then the copy that could not be made
    built = 0;
    EXPECT_EQ(refusalAtLoad(fileOf({pattern, wrong_queue}), network), "");  // cannot tell which of the two refuses it
    // A description that needs no function in place is accepted, and the element is followed from there
    built = 0;
    const std::string refusal = refusalAtLoad(fileOf({pattern, queue, wrong_pattern}), network);
    EXPECT_TRUE(contains(refusal, "command 3 of 3")) << refusal;
}

TEST(ScenarioFile, AValidFileGivesTheResultsOfItsCommandsAppliedOneByOne) {
    // Every kind of change: full functions, patterns in sequence on one queue, an update, random outages, a removal, a
    // clear, written out of order
    const std::vector<std::string> commands = {
        R"({"t_start": 30, "command": "change_network_characteristics", "nodes": [], "links": [{"from": "ARP_1", "to": "SCADA"}],
            "delay_function": {"type": "pattern", "pattern": "ddos", "intensity": 1.5, "ramp": 2, "duration": 10},
            "drop_function": {"type": "pattern", "pattern": "packet_loss", "rate": 0.3, "mean_burst": 0.5, "duration": 10}})",
        R"({"t_start": 5, "command": "change_network_characteristics", "nodes": ["substation_3"], "links": [],
            "delay_function": {"type": "lognormal", "mean": 0.05, "stddev": 0.02, "fifo": true},
            "drop_function": {"type": "gilbert_elliott", "mean_good_duration": 5, "mean_bad_duration": 1, "p_loss_bad": 0.8}})",
        R"({"t_start": 12, "command": "change_network_characteristics", "nodes": ["ARP_2"], "links": [],
            "drop_function": {"type": "pattern", "pattern": "flapping", "mean_up": 3, "mean_down": 2}})",
        R"({"t_start": 20, "command": "change_network_characteristics", "nodes": [], "links": [{"from": "substation_1", "to": "ARP_1"}],
            "delay_function": {"type": "queue", "update": true, "relative_times": true,
                               "background_load": {"type": "linear", "times": [0, 2, 8, 8.001], "values": [0.0, 1.2, 1.2, 0.0]}}})",
        R"({"t_start": 35, "command": "change_network_characteristics", "nodes": [], "links": [{"from": "ARP_1", "to": "SCADA"}],
            "delay_function": {"type": "pattern", "pattern": "latency", "extra_delay": 0.3, "duration": 10}})",
        R"({"t_start": 25, "command": "change_network_characteristics", "nodes": ["substation_2"], "links": [],
            "corruption_functions": [{"type": "drift", "rate": 0.002, "cap": 0.05, "relative": true, "signals": ["*"], "duration": 20}]})",
        R"({"t_start": 40, "command": "clear_network_contingencies"})",
        R"({"t_start": 45, "command": "change_network_characteristics", "nodes": ["substation_3"], "links": [],
            "delay_function": {}, "drop_function": {}})",
        R"({"t_start": 48, "command": "change_network_characteristics", "nodes": ["substation_4"], "links": [],
            "delay_function": {"type": "queue", "service_time": {"type": "exponential", "mean": 0.01}},
            "drop_function": {"type": "outage_repair", "relative_times": true, "first_transition_at": 1,
                              "up_duration": {"type": "exponential", "mean": 4}, "down_duration": {"type": "fixed", "value": 1}}})",
        R"({"t_start": 52, "command": "change_network_characteristics", "nodes": ["substation_4"], "links": [],
            "delay_function": {"type": "pattern", "pattern": "degraded_capacity", "factor": 0.5, "duration": 5}})",
    };
    auto run = [&commands](bool from_file) {
        SessionDirectory directory;
        SessionOptions options;
        if (from_file) {
            std::string text = "[";
            for (const auto& command : commands) text += (text.size() > 1 ? "," : "") + command;
            options.scenario_text = text + "]";
        }
        Session session(directory, options);
        if (!from_file) {
            // What loading the file did before it was checked: each command handed to the handler, in the order written
            for (const auto& command : commands) session.handler().applyScenario(json::parse(command), Mode::Execute);
        }
        for (const char* source : {"substation_1", "substation_2", "substation_3", "substation_4"}) session.sendMeasurements(source, 0.1, 70, 0.1);
        session.run(80);
        json states = json::array();
        for (const std::string& node : session.model().listNodes()) {
            states.push_back(session.model().getNodeState(node));
            states.push_back(session.model().getNodeConfig(node));
            for (const std::string& destination : session.model().listDestinations(node)) {
                states.push_back(session.model().getLinkState(node, destination));
                states.push_back(session.model().getLinkConfig(node, destination));
            }
        }
        return std::make_pair(session.receptions(), states);
    };
    const auto one_by_one = run(false);
    const auto from_file = run(true);
    EXPECT_GT(one_by_one.first.size(), 1500u);
    EXPECT_LT(one_by_one.first.size(), 2700u);  // the losses of the file acted
    EXPECT_EQ(from_file.first, one_by_one.first);
    EXPECT_EQ(from_file.second, one_by_one.second);
}

TEST(ScenarioFile, TheExampleFilesOfTheDocumentationLoad) {
    const std::filesystem::path examples = IFM_EXAMPLES_DIR;
    struct Example {
        std::string cyber_config, scenarios, control_centre;
    };
    for (const auto& [cyber_config, scenarios, control_centre] : std::vector<Example>{
             {"4Bus/cyber_config.json", "4Bus/scenarios.json", "SCADA"},
             {"4Bus/cyber_config_queueing.json", "4Bus/scenarios_queueing.json", "SCADA"},
             {"4Bus/cyber_config_generator.json", "4Bus/scenarios_patterns.json", "SCADA"},
             {"4Bus/cyber_config_stochastic.json", "4Bus/scenarios_stochastic.json", "SCADA"},
             {"4Bus/cyber_config.json", "4Bus/scenarios_integrity.json", "SCADA"},
             {"4Bus_PSCC/cyber_config.json", "4Bus_PSCC/scenarios_base.json", "CC"},
             {"4Bus_PSCC/cyber_config.json", "4Bus_PSCC/scenarios_MITM.json", "CC"},
             {"4Bus_PSCC/cyber_config.json", "4Bus_PSCC/scenarios_corruption.json", "CC"}}) {
        std::ifstream cyber_stream(examples / cyber_config), scenario_stream(examples / scenarios);
        ASSERT_TRUE(cyber_stream.is_open() && scenario_stream.is_open()) << scenarios;
        const std::string scenario_text((std::istreambuf_iterator<char>(scenario_stream)), std::istreambuf_iterator<char>());
        json network = json::parse(cyber_stream);
        if (network.contains("generator")) network = ifm::generateNetwork(network).config;  // what ifm_generate_network writes
        EXPECT_EQ(refusalAtLoad(scenario_text, network, control_centre), "") << scenarios;
    }
}

TEST(ScenarioFile, APatternOfAnExampleIsRefusedOnTheNetworkBeforeItIsGenerated) {
    // The patterns example goes with the generated network. On the description the generator starts from, the links
    // have no queue: the session stopped at the time of the pattern, and now does not start.
    const std::filesystem::path examples = IFM_EXAMPLES_DIR;
    std::ifstream cyber_stream(examples / "4Bus/cyber_config_generator.json"), scenario_stream(examples / "4Bus/scenarios_patterns.json");
    ASSERT_TRUE(cyber_stream.is_open() && scenario_stream.is_open());
    const std::string scenario_text((std::istreambuf_iterator<char>(scenario_stream)), std::istreambuf_iterator<char>());
    EXPECT_EQ(refusalAtLoad(scenario_text, json::parse(cyber_stream)),
              "Scenario file <file>: command 2 of 4 (\"change_network_characteristics\", t_start 60) is refused for link 'ARP_2' to 'SCADA': "
              "Pattern 'ddos' needs an element with a \"queue\" delay function");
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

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

#include "CommandReply.h"
#include "FunctionRegistry.h"
#include "IntegrityRecord.h"
#include "MessageMark.h"
#include "NetworkGenerator.h"
#include "ScenarioHandlerHarness.h"
#include "TestDoubles.h"

#include <gtest/gtest.h>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <future>
#include <spdlog/sinks/ostream_sink.h>
#include <spdlog/spdlog.h>

#include <filesystem>
#include <fstream>
#include <initializer_list>
#include <iterator>
#include <optional>
#include <sstream>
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

// Forged messages (ForgedMessages.h) need a path from their node: the check of the file follows the network
TEST(ScenarioFile, ForgedMessagesWithoutAPathAreRefusedAtLoad) {
    EXPECT_EQ(refusalAtLoad(fileOf({
        R"({"t_start": 30, "command": "change_network_characteristics", "nodes": ["substation_1"], "links": [],
            "corruption_functions": [{"type": "pattern", "pattern": "forged_messages", "destination": "SCADA", "rate": 100, "duration": 10}]})"})), "");
    std::string refusal = refusalAtLoad(fileOf({
        R"({"t_start": 30, "command": "change_network_characteristics", "nodes": ["substation_1"], "links": [],
            "corruption_functions": [{"type": "pattern", "pattern": "forged_messages", "destination": "SCADDA", "rate": 100}]})"}));
    EXPECT_TRUE(contains(refusal, "is refused for node 'substation_1': the destination 'SCADDA' of the messages injected at substation_1 is not a node of the network")) << refusal;
    refusal = refusalAtLoad(fileOf({
        R"({"t_start": 30, "command": "change_network_characteristics", "nodes": [], "links": [{"from": "substation_1", "to": "ARP_1"}],
            "corruption_functions": [{"type": "pattern", "pattern": "forged_messages", "destination": "SCADA", "rate": 100}]})"}));
    EXPECT_TRUE(contains(refusal, "is refused for link 'substation_1' to 'ARP_1': Pattern 'forged_messages': the messages leave from a node")) << refusal;
}

// The forged messages of the model total 20000 messages per second at most, at every time of the file: the windows
// that overlap add up, a window that is over and a clear give their room back
// A live command: the bound counts the nodes of the command together; a command for a later time is checked when it
// is received, and again at its time, where a contingency beyond the bound is not applied
TEST(ScenarioCommands, TheTotalRateOfTheForgedMessagesIsBoundedForTheWholeCommand) {
    SessionDirectory directory;
    Session session(directory, SessionOptions{});
    const auto forged = [](json nodes, double rate, double t_start) {
        return json{{"t_start", t_start}, {"command", "change_network_characteristics"}, {"nodes", nodes}, {"links", json::array()},
                    {"corruption_functions", json::array({{{"type", "pattern"}, {"pattern", "forged_messages"}, {"destination", "SCADA"},
                                                           {"rate", rate}, {"duration", 5}}})}};
    };
    const auto forgedOn = [&session](const std::string& node) {
        return session.model().getNodeState(node).value("integrity_contingencies", json::array()).size();
    };
    const std::string refusal = session.send(forged({"substation_1", "substation_2"}, 15000, 0)).at("status");
    EXPECT_TRUE(contains(refusal, "would total 30000 messages per second, above the bound of 20000")) << refusal;
    EXPECT_EQ(forgedOn("substation_1"), 0u);
    EXPECT_EQ(forgedOn("substation_2"), 0u);
    EXPECT_EQ(session.send(forged({"substation_1", "substation_2"}, 10000, 0)).at("status"), "OK");
    EXPECT_EQ(forgedOn("substation_1"), 1u);
    EXPECT_EQ(forgedOn("substation_2"), 1u);
    // Over at 5. Two commands for a later time, each within the bound when it is received
    session.run(6);
    EXPECT_EQ(session.send(forged({"substation_3"}, 15000, 10)).at("status"), "OK");
    EXPECT_EQ(session.send(forged({"substation_4"}, 15000, 10)).at("status"), "OK");
    session.run(10.5);
    EXPECT_EQ(forgedOn("substation_3") + forgedOn("substation_4"), 1u);
}

// A command for a later time counts, when it is received, the contingencies that are not over by its time; at its time
// it is checked again. A command for several nodes that clears them gives back their room
TEST(ScenarioCommands, ACommandForALaterTimeCountsWhatIsNotOverByItsTime) {
    SessionDirectory directory;
    Session session(directory, SessionOptions{});
    const auto forged = [](json nodes, json list, double t_start) {
        return json{{"t_start", t_start}, {"command", "change_network_characteristics"}, {"nodes", nodes}, {"links", json::array()},
                    {"corruption_functions", list}};
    };
    const auto flow = [](double rate) {
        return json{{"type", "pattern"}, {"pattern", "forged_messages"}, {"destination", "SCADA"}, {"rate", rate}, {"duration", 5}};
    };
    const auto forgedOn = [&session](const std::string& node) {
        return session.model().getNodeState(node).value("integrity_contingencies", json::array()).size();
    };
    EXPECT_EQ(session.send(forged({"substation_1"}, json::array({flow(20000)}), 0)).at("status"), "OK");  // [0, 5)
    session.run(1);
    EXPECT_EQ(session.send(forged({"substation_3", "substation_4"}, json::array({flow(10000)}), 10)).at("status"), "OK");
    const std::string refusal = session.send(forged({"substation_3"}, json::array({flow(20000)}), 4)).at("status");
    EXPECT_TRUE(contains(refusal, "would total 40000 messages per second")) << refusal;
    session.run(11);
    EXPECT_EQ(forgedOn("substation_3") + forgedOn("substation_4"), 2u);
    // Two nodes with 10 000 each, cleared by a command for both that gives each 10 000 again
    session.run(16);
    EXPECT_EQ(session.send(forged({"substation_1", "substation_2"}, json::array({flow(10000)}), 0)).at("status"), "OK");
    EXPECT_EQ(forgedOn("substation_1") + forgedOn("substation_2"), 2u);
    EXPECT_EQ(session.send(forged({"substation_1", "substation_2"}, json::array({{{"type", "pattern"}, {"pattern", "clear"}}, flow(10000)}), 0)).at("status"),
              "OK");
    EXPECT_EQ(forgedOn("substation_1") + forgedOn("substation_2"), 2u);
}

// A window that ends at the instant of a later command of the file leaves its room, at load and when the command acts
TEST(ScenarioFile, AWindowThatEndsAtTheInstantOfACommandLeavesItsRoom) {
    const auto forged = [](double t, const char* node, double duration) {
        return "{\"t_start\": " + std::to_string(t) + R"(, "command": "change_network_characteristics", "nodes": [")" + node +
               R"("], "links": [], "corruption_functions": [{"type": "pattern", "pattern": "forged_messages", "destination": "SCADA", "rate": 20000, "duration": )" +
               std::to_string(duration) + "}]}";
    };
    const std::string file = fileOf({forged(20, "substation_1", 10), forged(30, "substation_3", 5)});
    EXPECT_EQ(refusalAtLoad(file), "");
    SessionDirectory directory;
    SessionOptions options;
    options.scenario_text = file;
    Session session(directory, options);
    session.run(31);
    EXPECT_EQ(session.model().getNodeState("substation_3").value("integrity_contingencies", json::array()).size(), 1u);
}

TEST(ScenarioFile, TheTotalRateOfTheForgedMessagesIsBoundedAtLoad) {
    const auto forged = [](double t, const char* node, double rate, double duration) {
        return "{\"t_start\": " + std::to_string(t) + R"(, "command": "change_network_characteristics", "nodes": [")" + node +
               R"("], "links": [], "corruption_functions": [{"type": "pattern", "pattern": "forged_messages", "destination": "SCADA", "rate": )" +
               std::to_string(rate) + R"(, "duration": )" + std::to_string(duration) + "}]}";
    };
    const std::string clear_node = R"({"t_start": 25, "command": "change_network_characteristics", "nodes": ["substation_1"], "links": [],
        "corruption_functions": [{"type": "pattern", "pattern": "clear"}]})";
    const std::string clear_all = R"({"t_start": 25, "command": "clear_network_contingencies"})";
    // Exactly the bound over two nodes
    EXPECT_EQ(refusalAtLoad(fileOf({forged(20, "substation_1", 15000, 10), forged(22, "substation_3", 5000, 10)})), "");
    // One more message per second while both are in force
    std::string refusal = refusalAtLoad(fileOf({forged(20, "substation_1", 15000, 10), forged(22, "substation_3", 5000.5, 10)}));
    EXPECT_TRUE(contains(refusal, "command 2 of 2")) << refusal;
    EXPECT_TRUE(contains(refusal, "would total 20000.5 messages per second, above the bound of 20000 messages per second")) << refusal;
    EXPECT_TRUE(contains(refusal, "ddos")) << refusal;
    // The first one is over by then
    EXPECT_EQ(refusalAtLoad(fileOf({forged(20, "substation_1", 15000, 10), forged(30, "substation_3", 20000, 10)})), "");
    // A clear of the node, or of the network, gives its room back
    EXPECT_EQ(refusalAtLoad(fileOf({forged(20, "substation_1", 15000, 10), clear_node, forged(26, "substation_3", 20000, 10)})), "");
    EXPECT_EQ(refusalAtLoad(fileOf({forged(20, "substation_1", 15000, 10), clear_all, forged(26, "substation_3", 20000, 10)})), "");
    EXPECT_NE(refusalAtLoad(fileOf({forged(20, "substation_1", 15000, 10), forged(20, "substation_2", 15000, 10), clear_node,
                                    forged(26, "substation_3", 20000, 10)})), "");
}

// The contingencies of the cyber configuration file are in force at load: they count until the end of their window
TEST(ScenarioFile, TheForgedMessagesInForceAtLoadCountUntilTheirEnd) {
    json network = smallNetwork();
    network["nodes_characteristics"] = json::array({{{"node", "substation_1"}, {"corruption_functions", json::array({{
        {"type", "pattern"}, {"pattern", "forged_messages"}, {"destination", "SCADA"}, {"rate", 15000}, {"duration", 5}}})}}});
    const auto forged = [](double t) {
        return "{\"t_start\": " + std::to_string(t) + R"(, "command": "change_network_characteristics", "nodes": ["substation_3"], "links": [],
            "corruption_functions": [{"type": "pattern", "pattern": "forged_messages", "destination": "SCADA", "rate": 20000, "duration": 1}]})";
    };
    const std::string refusal = refusalAtLoad(fileOf({forged(3)}), network);
    EXPECT_TRUE(contains(refusal, "would total 35000 messages per second")) << refusal;
    EXPECT_EQ(refusalAtLoad(fileOf({forged(10)}), network), "");
    // Over at 5: a command at 5 has the room
    EXPECT_EQ(refusalAtLoad(fileOf({forged(5)}), network), "");
    // A clear of the node in the file gives back its room from then on
    const std::string clear = R"({"t_start": 3, "command": "change_network_characteristics", "nodes": ["substation_1"], "links": [],
        "corruption_functions": [{"type": "pattern", "pattern": "clear"}]})";
    EXPECT_EQ(refusalAtLoad(fileOf({clear, forged(3)}), network), "");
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

namespace {

/**
 * What the model makes of a list of commands when nothing checks them first: each one is handed to the handler for
 * execution, as the commands of a file are once the file is accepted, and the session runs to 100 s. The message of
 * the command that the caller is refused, or of the element that a staggered change had to pass over, or of the
 * command that was not applied at its time (the session then runs to its end), or "" when all of them run.
 */
std::string failureInTheModel(const json& commands) {
    SessionDirectory directory;
    Session session(directory, SessionOptions{});
    try {
        for (const auto& command : commands) session.handler().applyScenario(command, Mode::Execute);
        session.run(100);
    } catch (const std::invalid_argument& e) {
        return e.what();
    }
    const std::vector<PassedOverElement> passed_over = session.handler().passedOverByStaggeredChanges();
    if (!passed_over.empty()) return passed_over.front().text;
    const std::vector<ChangeNotApplied> not_applied = session.handler().changesNotApplied();
    return not_applied.empty() ? "" : not_applied.front().text;
}

json changeOf(double t_start, const json& elements, const json& delay_function) {
    json command = {{"t_start", t_start}, {"command", "change_network_characteristics"}, {"nodes", json::array()}, {"links", json::array()},
                    {"delay_function", delay_function}};
    command.update(elements);
    return command;
}

const json kArp1ToScada = {{"links", json::array({linkBetween("ARP_1", "SCADA")})}};

}  // namespace

TEST(ScenarioFile, TheCheckFollowsAClearAsTheModelDoes) {
    // A pattern in force sets parameters in the description of its queue, which a later update can be refused for; a
    // clear_network_contingencies takes them away. The check must give the verdict of the model in both cases.
    const json clear = {{"t_start", 40}, {"command", "clear_network_contingencies"}};
    struct Case {
        json pattern, update;
        std::string refusal_without_the_clear;
    };
    const std::vector<Case> cases = {
        {{{"type", "pattern"}, {"pattern", "ddos"}, {"duration", 100}}, {{"type", "queue"}, {"update", true}, {"servers", 2}}, "'background_load' needs a single server"},
        {{{"type", "pattern"}, {"pattern", "degraded_capacity"}, {"factor", 0.5}, {"duration", 20}}, {{"type", "queue"}, {"update", true}, {"max_queue_bytes", 20000}}, ""},
    };
    for (const auto& c : cases) {
        const json first = changeOf(10, kArp1ToScada, c.pattern);
        const json third = changeOf(50, kArp1ToScada, c.update);

        const json with_the_clear = json::array({first, clear, third});
        ASSERT_EQ(failureInTheModel(with_the_clear), "") << c.update.dump();
        EXPECT_EQ(refusalAtLoad(with_the_clear.dump()), "") << c.update.dump();

        const json without_the_clear = json::array({first, third});
        const std::string in_the_model = failureInTheModel(without_the_clear);
        const std::string at_load = refusalAtLoad(without_the_clear.dump());
        EXPECT_EQ(in_the_model.empty(), at_load.empty()) << "model: " << in_the_model << "\nload: " << at_load;
        EXPECT_TRUE(contains(in_the_model, c.refusal_without_the_clear)) << in_the_model;
        EXPECT_TRUE(contains(at_load, c.refusal_without_the_clear)) << at_load;
        if (!at_load.empty()) EXPECT_TRUE(contains(at_load, "command 2 of 2")) << at_load;

        // The clear written first in the file acts at its time all the same
        EXPECT_EQ(refusalAtLoad(json::array({clear, third, first}).dump()), "") << c.update.dump();
        // A clear before the pattern takes nothing away from it
        const json early_clear = {{"t_start", 5}, {"command", "clear_network_contingencies"}};
        EXPECT_EQ(refusalAtLoad(json::array({first, early_clear, third}).dump()).empty(), at_load.empty());
    }
}

TEST(ScenarioFile, AFileThatTheCheckAcceptsWithAClearGivesTheQueueOfTheModel) {
    const json flood = changeOf(10, kArp1ToScada, {{"type", "pattern"}, {"pattern", "ddos"}, {"duration", 20}});
    const json clear = {{"t_start", 40}, {"command", "clear_network_contingencies"}};
    const json update = changeOf(50, kArp1ToScada, {{"type", "queue"}, {"update", true}, {"servers", 2}});
    SessionDirectory directory;
    SessionOptions options;
    const json nominal = [&] {
        Session session(directory, options);
        return session.model().getLinkConfig("ARP_1", "SCADA").at("delay_function");
    }();
    options.scenario_text = json::array({flood, clear, update}).dump();
    Session session(directory, options);
    session.run(60);
    json expected = nominal;
    expected["servers"] = 2;
    EXPECT_EQ(session.model().getLinkConfig("ARP_1", "SCADA").at("delay_function"), expected);
}

TEST(ScenarioFile, AnElementThatAStoppedStaggeredChangeNeverReachesIsNotChecked) {
    // The pattern goes to a link at 10 s and to a link that does not exist at 30 s. A clear at 20 s stops the change
    // before the second one: the model runs the file. Without the clear, the change reaches it and the model refuses
    // it for that link, which it passes over.
    json link_first = changeOf(10, {{"links", json::array({linkBetween("ARP_1", "SCADA"), linkBetween("substation_1", "SCADA")})}},
                               {{"type", "pattern"}, {"pattern", "latency"}, {"extra_delay", 0.2}, {"duration", 100}});
    link_first["stagger"] = 20;
    const json clear = {{"t_start", 20}, {"command", "clear_network_contingencies"}};

    ASSERT_EQ(failureInTheModel(json::array({link_first, clear})), "");
    EXPECT_EQ(refusalAtLoad(json::array({link_first, clear}).dump()), "");
    EXPECT_EQ(refusalAtLoad(json::array({clear, link_first}).dump()), "");
    ASSERT_NE(failureInTheModel(json::array({link_first})), "");
    EXPECT_TRUE(contains(refusalAtLoad(json::array({link_first}).dump()), "is refused for link 'substation_1' to 'SCADA'"));

    // A clear at the instant of the first element: written after the command it stops it, written before it does not
    json at_the_start = clear;
    at_the_start["t_start"] = 10;
    EXPECT_EQ(failureInTheModel(json::array({link_first, at_the_start})), "");
    EXPECT_EQ(refusalAtLoad(json::array({link_first, at_the_start}).dump()), "");
    EXPECT_NE(failureInTheModel(json::array({at_the_start, link_first})), "");
    EXPECT_TRUE(contains(refusalAtLoad(json::array({at_the_start, link_first}).dump()), "command 2 of 2"));
    // A clear before the first element finds nothing in progress
    json before = clear;
    before["t_start"] = 5;
    EXPECT_NE(failureInTheModel(json::array({link_first, before})), "");
    EXPECT_NE(refusalAtLoad(json::array({link_first, before}).dump()), "");
}

TEST(StaggeredChange, AnElementThatRefusesTheChangeAtItsTurnIsPassedOverAndTheSessionGoesOn) {
    // A delay pattern goes to three links, 10 s apart from 10 s on. The command is accepted: the three links have a
    // queue. At 15 s the second link gets a fixed delay, so that it has no queue when its turn comes at 20 s and the
    // model refuses the pattern for it. Nobody waits for an answer then: the link is passed over and the refusal is
    // kept, the first link keeps the pattern, the third one gets it at 30 s, and the session runs to its end. The
    // command also has a corruption function and a backup path, which the model would accept for the second link:
    // a link that is passed over gets nothing of the command.
    SessionDirectory directory;
    Session session(directory, SessionOptions{});
    session.run(5);
    json staggered = changeOf(10, {{"links", json::array({linkBetween("substation_1", "ARP_1"), linkBetween("substation_2", "ARP_1"),
                                                         linkBetween("ARP_1", "SCADA")})}},
                              {{"type", "pattern"}, {"pattern", "latency"}, {"extra_delay", 0.2}, {"duration", 100}});
    staggered["stagger"] = 10;
    staggered["corruption_functions"] = json::array({{{"type", "drift"}, {"rate", 0.001}, {"cap", 0.03}, {"start", 30}, {"duration", 120},
                                                      {"signals", json::array({"NETWORK_B1_U_value"})}}});
    staggered["backup"] = {{"switchover", 5}};
    const json untouched = session.model().getLinkConfig("substation_2", "ARP_1");
    ASSERT_EQ(session.sendLive(staggered).at("status"), "OK");
    session.run(15);
    EXPECT_TRUE(session.handler().passedOverByStaggeredChanges().empty());
    const json fixed = {{"command", "change_network_characteristics"}, {"nodes", json::array()},
                        {"links", json::array({linkBetween("substation_2", "ARP_1")})},
                        {"delay_function", {{"type", "fixed"}, {"delay", 0.1}}}};
    ASSERT_EQ(session.sendLive(fixed).at("status"), "OK");

    ASSERT_NO_THROW(session.run(60));

    const std::vector<PassedOverElement> passed_over = session.handler().passedOverByStaggeredChanges();
    ASSERT_EQ(passed_over.size(), 1u);
    EXPECT_TRUE(passed_over[0].is_link);
    EXPECT_EQ(passed_over[0].name, "substation_2");
    EXPECT_EQ(passed_over[0].destination, "ARP_1");
    EXPECT_EQ(passed_over[0].started_at, 10);
    EXPECT_EQ(passed_over[0].time, 20);
    ASSERT_TRUE(passed_over[0].command);
    EXPECT_EQ(*passed_over[0].command, staggered);
    EXPECT_TRUE(contains(passed_over[0].refusal, "needs an element with a \"queue\" delay function")) << passed_over[0].refusal;
    EXPECT_TRUE(contains(passed_over[0].text, "The link from substation_2 to ARP_1 did not get the staggered change at 20 s")) << passed_over[0].text;
    EXPECT_TRUE(session.handler().passedOverByStaggeredChanges(1).empty());

    EXPECT_TRUE(contains(session.model().getLinkConfig("substation_1", "ARP_1").at("delay_function").dump(), "latency"));
    EXPECT_TRUE(contains(session.model().getLinkConfig("ARP_1", "SCADA").at("delay_function").dump(), "latency"));
    EXPECT_TRUE(session.model().getLinkConfig("substation_1", "ARP_1").contains("backup"));
    // The second link: the fixed delay it was given at 15 s, and for the rest what it had before the command
    json expected = untouched;
    expected["delay_function"] = {{"type", "fixed"}, {"delay", 0.1}};
    EXPECT_EQ(session.model().getLinkConfig("substation_2", "ARP_1"), expected);
}

TEST(ScenarioFile, AStaggeredChangeThatAClearStoppedBeforeTheRestartIsNotChecked) {
    // ARP_7 does not exist and would get the change at 40 s, after the restart at 30 s, had the clear of 20 s not
    // stopped the change: the session applies nothing of the command
    forgetDumps();
    SessionDirectory directory;
    SessionOptions options;
    options.dump_period = 30;
    {
        Session first(directory, options);
        first.run(35);
    }
    const json staggered = {{"t_start", 10}, {"stagger", 15}, {"command", "change_network_characteristics"}, {"nodes", json::array({"ARP_1", "ARP_2", "ARP_7"})},
                            {"links", json::array()}, {"drop_function", {{"type", "pattern"}, {"pattern", "failure"}, {"duration", 100}}}};
    const json clear = {{"t_start", 20}, {"command", "clear_network_contingencies"}};
    options.scenario_text = json::array({staggered, clear}).dump();
    EXPECT_NO_THROW(Session(directory, options, 30.0));
    options.scenario_text = json::array({staggered}).dump();
    try {
        Session restarted(directory, options, 30.0);
        ADD_FAILURE() << "the file loaded";
    } catch (const std::invalid_argument& e) {
        EXPECT_TRUE(contains(e.what(), "is refused for node 'ARP_7': ARP_7 does not exist")) << e.what();
    }
    forgetDumps();
}

TEST(ScenarioFile, AClearIsFollowedOnAnElementThatTheCheckMeetsAfterIt) {
    // A session restarted at 30 s from a dump in which a flood is in force on the link. The command that started it
    // is before the session; the check meets the link at the update of 50 s, after the clear of 40 s.
    forgetDumps();
    SessionDirectory directory;
    SessionOptions options;
    options.dump_period = 30;
    const json flood = changeOf(10, kArp1ToScada, {{"type", "pattern"}, {"pattern", "ddos"}, {"duration", 200}});
    const json clear = {{"t_start", 40}, {"command", "clear_network_contingencies"}};
    const json update = changeOf(50, kArp1ToScada, {{"type", "queue"}, {"update", true}, {"servers", 2}});
    options.scenario_text = json::array({flood, clear, update}).dump();
    json continuous;
    {
        Session first(directory, options);
        first.run(60);
        continuous = first.model().getLinkConfig("ARP_1", "SCADA");
    }
    {
        Session restarted(directory, options, 30.0);
        restarted.run(60);
        EXPECT_EQ(restarted.model().getLinkConfig("ARP_1", "SCADA"), continuous);
    }
    // Without the clear the flood is still in the description of the queue at 50 s: the update is refused
    options.scenario_text = json::array({flood, update}).dump();
    try {
        Session restarted(directory, options, 30.0);
        ADD_FAILURE() << "the file loaded";
    } catch (const std::invalid_argument& e) {
        EXPECT_TRUE(contains(e.what(), "command 2 of 2")) << e.what();
        EXPECT_TRUE(contains(e.what(), "'background_load' needs a single server")) << e.what();
    }
    forgetDumps();
}

namespace {

// A function whose factory fails with another exception than the refusals of the bundled models, as the factory of a
// plugin may
IFM_REGISTER_DROP_FUNCTION("test_table_lookup", "scenario handler tests", [](const nlohmann::json&, const ifm::FunctionContext&) -> std::shared_ptr<DropFunction> {
    throw std::runtime_error("the table of the function could not be read");
});
IFM_REGISTER_DELAY_FUNCTION("test_table_lookup", "scenario handler tests", [](const nlohmann::json&, const ifm::FunctionContext&) -> std::shared_ptr<DelayFunction> {
    throw std::out_of_range("the table of the function has no such row");
});

}  // namespace

TEST(ScenarioFile, ARefusalKeepsItsPlaceInTheFileWhateverTheFactoryThrows) {
    const std::string drop = R"({"t_start": 20, "command": "change_network_characteristics", "nodes": ["ARP_1"], "links": [],
                                 "drop_function": {"type": "test_table_lookup"}})";
    EXPECT_EQ(refusalAtLoad(fileOf({kValidCommand, drop})),
              "Scenario file <file>: command 2 of 2 (\"change_network_characteristics\", t_start 20) is refused for node 'ARP_1': "
              "the table of the function could not be read");
    // On an element that has a delay function and on one that has none
    for (const std::string elements : {R"("nodes": [], "links": [{"from": "ARP_1", "to": "SCADA"}])", R"("nodes": ["substation_1"], "links": [])"}) {
        const std::string delay = R"({"t_start": 20, "command": "change_network_characteristics", )" + elements + R"(, "delay_function": {"type": "test_table_lookup"}})";
        const std::string refusal = refusalAtLoad(fileOf({delay, kValidCommand}));
        EXPECT_TRUE(contains(refusal, "command 1 of 2 (\"change_network_characteristics\", t_start 20) is refused for ")) << refusal;
        EXPECT_TRUE(contains(refusal, ": the table of the function has no such row")) << refusal;
    }
}

TEST(ScenarioFile, AWrongCommandIsRefusedWhereverItsTimeLiesAlsoAfterTheEndOfTheSimulation) {
    // The handler is not told when the simulation ends (the end time comes from the job of the power system
    // simulator), and the event loop still runs the first event that follows the end time: the check takes no
    // account of it
    SessionDirectory directory;
    SessionOptions options;
    options.end_time = 100;
    options.scenario_text = fileOf({kValidCommand, R"({"t_start": 500, "command": "change_network_characteristics", "nodes": ["ARP_1"], "links": [],
                                                       "drop_function": {"type": "pattern", "pattern": "failure", "duraton": 5}})"});
    try {
        Session session(directory, options);
        ADD_FAILURE() << "the file loaded";
    } catch (const std::invalid_argument& e) {
        EXPECT_TRUE(contains(e.what(), "command 2 of 2 (\"change_network_characteristics\", t_start 500) is refused for node 'ARP_1': Pattern 'failure': unknown parameter 'duraton'")) << e.what();
    }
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
    // What the check could not tell is in the log of the start, with the place of the command and the element
    {
        std::ostringstream log;
        auto previous = spdlog::default_logger();
        spdlog::set_default_logger(std::make_shared<spdlog::logger>("test", std::make_shared<spdlog::sinks::ostream_sink_mt>(log)));
        built = 0;
        EXPECT_EQ(refusalAtLoad(fileOf({kValidCommand, pattern}), network), "");
        spdlog::set_default_logger(previous);
        EXPECT_TRUE(contains(log.str(), "command 2 of 2 (\"change_network_characteristics\", t_start 60) is not checked for node 'substation_1'")) << log.str();
        EXPECT_TRUE(contains(log.str(), "[warning]")) << log.str();
        EXPECT_FALSE(contains(log.str(), "command 1 of 2")) << log.str();
    }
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
             {"4Bus/cyber_config.json", "4Bus/scenarios_integrity_check.json", "SCADA"},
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

// --- Live commands that the model refuses by the time they are applied: nobody waits for an answer then ----------------

namespace {

const json kLatency = {{"type", "pattern"}, {"pattern", "latency"}, {"extra_delay", 0.2}, {"duration", 100}};

json fixedDelayOn(const json& link) {
    return {{"command", "change_network_characteristics"}, {"nodes", json::array()}, {"links", json::array({link})},
            {"delay_function", {{"type", "fixed"}, {"delay", 0.1}}}};
}

}  // namespace

TEST(LiveCommands, ACommandSentForLaterThatTheModelRefusesByThenChangesNothingAndTheSessionGoesOn) {
    // A delay pattern is sent at 3 s for 20 s, on two links that have a queue: accepted. At 10 s the second link gets
    // a fixed delay, so the model refuses the pattern for it at 20 s. Neither link gets the pattern, as for a command
    // refused when it arrives, and the session runs to its end.
    SessionDirectory directory;
    Session session(directory, SessionOptions{});
    session.run(3);
    const double received = session.now();
    const json later = changeOf(20, {{"links", json::array({linkBetween("substation_1", "ARP_1"), linkBetween("substation_2", "ARP_1")})}}, kLatency);
    ASSERT_EQ(session.sendLive(later).at("status"), "OK");
    session.run(10);
    ASSERT_EQ(session.sendLive(fixedDelayOn(linkBetween("substation_2", "ARP_1"))).at("status"), "OK");
    session.run(15);
    const json first_link = session.model().getLinkConfig("substation_1", "ARP_1");
    const json second_link = session.model().getLinkConfig("substation_2", "ARP_1");
    ASSERT_EQ(second_link.at("delay_function").at("type"), "fixed");

    ASSERT_NO_THROW(session.run(60));

    EXPECT_EQ(session.model().getLinkConfig("substation_1", "ARP_1"), first_link);
    EXPECT_EQ(session.model().getLinkConfig("substation_2", "ARP_1"), second_link);
    const std::vector<ChangeNotApplied> not_applied = session.handler().changesNotApplied();
    ASSERT_EQ(not_applied.size(), 1u);
    EXPECT_EQ(not_applied[0].text, "The change of the network received at " + std::to_string(static_cast<int>(received)) +
                              " s was not applied at 20 s: the link from substation_2 to ARP_1 refuses it: "
                              "Pattern 'latency' needs an element with a \"queue\" delay function");
    // For whoever reports it: the command as it was received, when it was to be applied, and the refusal alone
    ASSERT_TRUE(not_applied[0].command);
    EXPECT_EQ(*not_applied[0].command, later);
    EXPECT_EQ(not_applied[0].time, 20);
    EXPECT_EQ(not_applied[0].refusal, "the link from substation_2 to ARP_1 refuses it: Pattern 'latency' needs an element with a \"queue\" delay function");
    EXPECT_TRUE(session.handler().changesNotApplied(1).empty());

    // A command sent for later that the model still accepts at its time is applied as before
    const json again = changeOf(70, {{"links", json::array({linkBetween("substation_1", "ARP_1")})}}, kLatency);
    ASSERT_EQ(session.sendLive(again).at("status"), "OK");
    session.run(80);
    EXPECT_TRUE(contains(session.model().getLinkConfig("substation_1", "ARP_1").at("delay_function").dump(), "latency"));
    EXPECT_EQ(session.handler().changesNotApplied().size(), 1u);
}

TEST(LiveCommands, ACommandThatAnotherOneOfTheSameInstantMakesWrongChangesNothingAndTheSessionGoesOn) {
    // Two commands arrive while the simulation runs, before it takes its next step: a fixed delay on a link, then a
    // delay pattern on that link and on another one. Each is checked when it arrives, against the link as it still
    // is, and both are accepted. The simulation thread applies them in order: the pattern finds the link without its
    // queue. It is not applied, on either link, and the session goes on.
    SessionDirectory directory;
    Session session(directory, SessionOptions{});
    session.run(3);
    const json other_link = session.model().getLinkConfig("substation_1", "ARP_1");
    ASSERT_EQ(session.sendLive(fixedDelayOn(linkBetween("substation_2", "ARP_1"))).at("status"), "OK");
    json pattern = changeOf(0, {{"links", json::array({linkBetween("substation_1", "ARP_1"), linkBetween("substation_2", "ARP_1")})}}, kLatency);
    pattern.erase("t_start");
    ASSERT_EQ(session.sendLive(pattern).at("status"), "OK");

    ASSERT_NO_THROW(session.run(60));

    EXPECT_EQ(session.model().getLinkConfig("substation_2", "ARP_1").at("delay_function").at("type"), "fixed");
    EXPECT_EQ(session.model().getLinkConfig("substation_1", "ARP_1"), other_link);
    const std::vector<ChangeNotApplied> not_applied = session.handler().changesNotApplied();
    ASSERT_EQ(not_applied.size(), 1u);
    EXPECT_TRUE(contains(not_applied[0].text, "s: the link from substation_2 to ARP_1 refuses it: Pattern 'latency' needs")) << not_applied[0].text;
}

TEST(LiveCommands, TheFirstElementOfAStaggeredCommandThatAnotherOneMakesWrongIsPassedOver) {
    // As above with a stagger: the first element of the staggered command gets its turn when the simulation thread
    // takes the command. It is passed over, and the second link gets the pattern 10 s later.
    SessionDirectory directory;
    Session session(directory, SessionOptions{});
    session.run(3);
    const double received = session.now();
    ASSERT_EQ(session.sendLive(fixedDelayOn(linkBetween("substation_2", "ARP_1"))).at("status"), "OK");
    json pattern = changeOf(0, {{"links", json::array({linkBetween("substation_2", "ARP_1"), linkBetween("substation_1", "ARP_1")})}}, kLatency);
    pattern.erase("t_start");
    pattern["stagger"] = 10;
    ASSERT_EQ(session.sendLive(pattern).at("status"), "OK");

    ASSERT_NO_THROW(session.run(60));

    EXPECT_EQ(session.model().getLinkConfig("substation_2", "ARP_1").at("delay_function").at("type"), "fixed");
    EXPECT_TRUE(contains(session.model().getLinkConfig("substation_1", "ARP_1").at("delay_function").dump(), "latency"));
    const std::vector<PassedOverElement> passed_over = session.handler().passedOverByStaggeredChanges();
    ASSERT_EQ(passed_over.size(), 1u);
    EXPECT_EQ(passed_over[0].name, "substation_2");
    EXPECT_EQ(passed_over[0].time, received);
}

TEST(StaggeredChange, AWindowThatIsOverAtTheTurnOfAnElementIsNotARefusal) {
    // The model refuses a corruption function whose window is over when a command arrives, and puts it in place
    // inactive when the command is applied later (ScenarioFile.ACheckThatDependsOnTheTimeOfApplicationStaysThere).
    // The same holds for the later elements of a staggered change: the window is open when the command arrives and
    // over at the turn of the second node, which gets the function, inactive, and is not passed over.
    SessionDirectory directory;
    Session session(directory, SessionOptions{});
    session.run(3);
    const json staggered = {{"command", "change_network_characteristics"}, {"t_start", 5}, {"stagger", 20}, {"links", json::array()},
                            {"nodes", json::array({"substation_1", "substation_2"})},
                            {"corruption_functions", json::array({{{"type", "frozen"}, {"signals", json::array({"A"})}, {"start", 5}, {"duration", 10}}})}};
    ASSERT_EQ(session.sendLive(staggered).at("status"), "OK");

    ASSERT_NO_THROW(session.run(40));

    EXPECT_TRUE(session.handler().passedOverByStaggeredChanges().empty());
    const json state = session.model().getNodeState("substation_2");
    ASSERT_TRUE(state.contains("corruption_functions")) << state.dump();
    EXPECT_EQ(state.at("corruption_functions")[0].at("active"), false);
}

TEST(LiveCommands, WithBothStartTimesTheAbsoluteOneIsUsed) {
    // What the schema of the start time (start_time.json) says: t_start_from_now is ignored next to t_start
    SessionDirectory directory;
    SessionOptions options;
    options.scenario_text = R"([{"t_start": 40, "t_start_from_now": 5, "command": "change_network_characteristics", "nodes": ["ARP_2"],
                                 "drop_function": {"type": "pattern", "pattern": "failure", "duration": 5}}])";
    Session session(directory, options);
    session.sendMeasurement("substation_3", "tick", 10);
    session.run(10);
    const json reply = session.sendLive({{"t_start", 30}, {"t_start_from_now", 5}, {"command", "change_network_characteristics"}, {"nodes", json::array({"ARP_1"})},
                                         {"drop_function", {{"type", "pattern"}, {"pattern", "failure"}, {"duration", 5}}}});
    ASSERT_EQ(reply.at("status"), "OK");
    session.sendMeasurement("substation_3", "tick", 20);
    session.run(20);
    EXPECT_FALSE(session.model().getNodeState("ARP_1").contains("drop_function"));  // not at 15 s
    session.sendMeasurement("substation_3", "tick", 41);
    session.run(41);
    EXPECT_EQ(session.model().getNodeState("ARP_1").at("drop_function").at("from"), 30.0);
    EXPECT_EQ(session.model().getNodeState("ARP_2").at("drop_function").at("from"), 40.0);
}

TEST(LiveCommands, AMalformedElementIsRefusedTheSameWayWithAndWithoutAStagger) {
    SessionDirectory directory;
    Session session(directory, SessionOptions{});
    const json failure = {{"type", "pattern"}, {"pattern", "failure"}, {"duration", 5}};
    const std::vector<std::pair<json, std::string>> cases = {
        {{{"links", json::array({{{"to", "SCADA"}}})}}, "links[0]: a link is given as {\"from\": <node>, \"to\": <node>}"},
        {{{"links", json::array({linkBetween("ARP_1", "SCADA"), {{"from", "ARP_2"}}})}}, "links[1]: a link is given as {\"from\": <node>, \"to\": <node>}"},
        {{{"links", json::array({"ARP_1"})}}, "links[0]: a link is given as {\"from\": <node>, \"to\": <node>}"},
        {{{"nodes", json::array({"ARP_1", 7})}}, "nodes[1]: a node is given by its name"},
        {{{"nodes", json::array({"ARP_1"})}, {"links", json::array({{{"from", "ARP_1"}, {"to", 3}}})}}, "links[0]: a link is given as {\"from\": <node>, \"to\": <node>}"},
    };
    for (const auto& [elements, refusal] : cases) {
        json command = {{"command", "change_network_characteristics"}, {"drop_function", failure}};
        command.update(elements);
        EXPECT_EQ(session.send(command).at("status"), refusal) << command.dump();
        EXPECT_EQ(session.sendLive(command).at("status"), refusal) << command.dump();
        command["t_start"] = 50;  // for later: refused when it is received all the same
        EXPECT_EQ(session.send(command).at("status"), refusal) << command.dump();
        command["stagger"] = 5;
        EXPECT_EQ(session.send(command).at("status"), refusal) << command.dump();
    }
    // Nothing was changed, not even the well-formed elements written before the wrong one
    session.sendMeasurement("substation_1", "tick", 60);
    session.run(60);
    EXPECT_FALSE(session.model().getNodeState("ARP_1").contains("drop_function"));
    EXPECT_FALSE(session.model().getLinkState("ARP_1", "SCADA").contains("drop_function"));
}

// --- Staggered application -----------------------------------------------------------------------------------------------

namespace {

/** A failure of 3 s on ARP_1, ARP_2 and the link from substation_1 to ARP_1, in that order. */
json staggeredFailure(double stagger) {
    return {{"command", "change_network_characteristics"},
            {"nodes", json::array({"ARP_1", "ARP_2"})},
            {"links", json::array({linkBetween("substation_1", "ARP_1")})},
            {"stagger", stagger},
            {"drop_function", {{"type", "pattern"}, {"pattern", "failure"}, {"duration", 3}}}};
}

/** Start of the failure that an element got (the window of its pattern), or -1 if it got none. */
double failureStart(Session& session, const std::string& node) {
    const json state = session.model().getNodeState(node);
    return state.contains("drop_function") ? state.at("drop_function").value("from", -1.0) : -1.0;
}

double linkFailureStart(Session& session, const std::string& from, const std::string& to) {
    const json state = session.model().getLinkState(from, to);
    return state.contains("drop_function") ? state.at("drop_function").value("from", -1.0) : -1.0;
}

}  // namespace

TEST(Stagger, EachElementGetsTheChangeOneStaggerAfterThePreviousNodesThenLinks) {
    SessionDirectory directory;
    SessionOptions options;
    json command = staggeredFailure(5);
    command["t_start"] = 10;
    options.scenario_text = json::array({command}).dump();
    Session session(directory, options);

    session.run(11);
    EXPECT_FALSE(session.model().getNodeState("ARP_1").at("available"));
    EXPECT_TRUE(session.model().getNodeState("ARP_2").at("available"));
    EXPECT_EQ(failureStart(session, "ARP_2"), -1.0);
    session.run(16);
    EXPECT_TRUE(session.model().getNodeState("ARP_1").at("available"));   // its 3 s are over
    EXPECT_FALSE(session.model().getNodeState("ARP_2").at("available"));
    EXPECT_EQ(linkFailureStart(session, "substation_1", "ARP_1"), -1.0);
    session.run(21);
    EXPECT_FALSE(session.model().getLinkState("substation_1", "ARP_1").at("available"));
    session.run(40);
    // The times of the pattern count from the instant at which each element got it
    EXPECT_EQ(failureStart(session, "ARP_1"), 10.0);
    EXPECT_EQ(session.model().getNodeState("ARP_1").at("drop_function").at("to"), 13.0);
    EXPECT_EQ(failureStart(session, "ARP_2"), 15.0);
    EXPECT_EQ(session.model().getNodeState("ARP_2").at("drop_function").at("to"), 18.0);
    EXPECT_EQ(linkFailureStart(session, "substation_1", "ARP_1"), 20.0);
    EXPECT_EQ(session.model().getLinkState("substation_1", "ARP_1").at("drop_function").at("to"), 23.0);
}

TEST(Stagger, ALiveCommandStartsAtItsTimeOrNow) {
    SessionDirectory directory;
    Session session(directory, SessionOptions{});
    session.run(3);
    double sent = session.now();  // the simulation time when the command arrives
    json later = staggeredFailure(4);
    later["t_start_from_now"] = 2;
    ASSERT_EQ(session.sendLive(later).at("status"), "OK");
    EXPECT_EQ(failureStart(session, "ARP_1"), -1.0);
    session.run(sent + 20);
    EXPECT_EQ(failureStart(session, "ARP_1"), sent + 2);
    EXPECT_EQ(failureStart(session, "ARP_2"), sent + 6);
    EXPECT_EQ(linkFailureStart(session, "substation_1", "ARP_1"), sent + 10);

    // Without a start time, the first element gets the change when the command arrives
    sent = session.now();
    ASSERT_EQ(session.sendLive(staggeredFailure(2.5)).at("status"), "OK");
    session.run(sent + 1);
    EXPECT_EQ(failureStart(session, "ARP_1"), sent);
    EXPECT_LT(failureStart(session, "ARP_2"), sent);  // still its first failure
    session.run(sent + 10);
    EXPECT_EQ(failureStart(session, "ARP_2"), sent + 2.5);
    EXPECT_EQ(linkFailureStart(session, "substation_1", "ARP_1"), sent + 5);
}

TEST(Stagger, TheTimeOfAnElementIsItsRankTimesTheStagger) {
    // Not a sum of staggers, which would drift: the eleventh element of a stagger of 0.1 s is 1 s after the first
    SessionDirectory directory;
    SessionOptions options;
    options.cyber_config = nationalNetwork(11, 2, false);
    json nodes = json::array();
    for (int s = 0; s < 11; s++) nodes.push_back("substation_" + std::to_string(s));
    options.scenario_text = json::array({{{"t_start", 10}, {"command", "change_network_characteristics"}, {"nodes", nodes}, {"links", json::array()},
                                          {"stagger", 0.1}, {"drop_function", {{"type", "pattern"}, {"pattern", "failure"}, {"duration", 3}}}}}).dump();
    Session session(directory, options);
    session.run(20);
    EXPECT_EQ(failureStart(session, "substation_3"), 10.0 + 3 * 0.1);
    EXPECT_EQ(failureStart(session, "substation_10"), 11.0);
}

TEST(Stagger, AStaggerOfZeroIsTheCommandWithoutStagger) {
    auto run = [](std::optional<double> stagger) {
        SessionDirectory directory;
        SessionOptions options;
        json command = staggeredFailure(0);
        command["t_start"] = 10;
        command["drop_function"] = {{"type", "pattern"}, {"pattern", "packet_loss"}, {"rate", 0.4}, {"duration", 20}};
        if (stagger) command["stagger"] = *stagger;
        else command.erase("stagger");
        options.scenario_text = json::array({command}).dump();
        Session session(directory, options);
        for (const char* source : {"substation_1", "substation_2", "substation_3"}) session.sendMeasurements(source, 0.1, 40, 0.1);
        session.run(50);
        return std::make_pair(session.receptions(), session.model().getNodeState("ARP_2"));
    };
    const auto without = run(std::nullopt);
    const auto zero = run(0.0);
    EXPECT_LT(without.first.size(), 1150u);  // the losses acted (1197 sent)
    EXPECT_EQ(zero.first, without.first);
    EXPECT_EQ(zero.second, without.second);
    EXPECT_EQ(without.second.at("drop_function").at("from"), 10.0);
}

TEST(Stagger, AWrongStaggerIsRefusedWithWhatToWrite) {
    SessionDirectory directory;
    Session session(directory, SessionOptions{});
    for (const json& wrong : {json(-1), json("2 s"), json(true), json::array({1, 2})}) {
        json command = staggeredFailure(0);
        command["stagger"] = wrong;
        const json reply = session.sendLive(command);
        EXPECT_EQ(reply.at("status"), "'stagger' is the time between two elements of the command, in seconds: a number, 0 or more") << wrong.dump();
    }
    EXPECT_EQ(failureStart(session, "ARP_1"), -1.0);

    // In a scenario file, at load
    json command = staggeredFailure(0);
    command["stagger"] = -2;
    command["t_start"] = 30;
    EXPECT_EQ(refusalAtLoad(json::array({command}).dump()),
              "Scenario file <file>: command 1 of 1 (\"change_network_characteristics\", t_start 30) is refused: "
              "'stagger' is the time between two elements of the command, in seconds: a number, 0 or more");
}

TEST(Stagger, AnElementThatDoesNotExistIsRefusedBeforeAnyElementIsChanged) {
    SessionDirectory directory;
    Session session(directory, SessionOptions{});
    json command = staggeredFailure(5);
    command["nodes"] = json::array({"ARP_1", "ARP_7"});
    const json reply = session.sendLive(command);
    EXPECT_EQ(reply.at("status"), "ARP_7 does not exist");
    session.run(30);
    EXPECT_EQ(failureStart(session, "ARP_1"), -1.0);
}

TEST(Stagger, AClearCancelsWhatHasNotBeenAppliedYet) {
    SessionDirectory directory;
    SessionOptions options;
    json first = staggeredFailure(5);   // 10, 15, 20
    first["t_start"] = 10;
    // A second command that has not started when the clear comes: it is not a contingency in progress, and stays
    json second = {{"t_start", 30}, {"command", "change_network_characteristics"}, {"nodes", json::array({"substation_3", "substation_4"})},
                   {"links", json::array()}, {"stagger", 5}, {"drop_function", {{"type", "pattern"}, {"pattern", "failure"}, {"duration", 3}}}};
    options.scenario_text = json::array({first, second, {{"t_start", 12}, {"command", "clear_network_contingencies"}}}).dump();
    Session session(directory, options);
    session.run(11);
    EXPECT_FALSE(session.model().getNodeState("ARP_1").at("available"));
    session.run(12.5);
    EXPECT_TRUE(session.model().getNodeState("ARP_1").at("available"));   // cleared
    session.run(50);
    EXPECT_EQ(failureStart(session, "ARP_2"), -1.0);
    EXPECT_EQ(linkFailureStart(session, "substation_1", "ARP_1"), -1.0);
    EXPECT_EQ(failureStart(session, "substation_3"), 30.0);
    EXPECT_EQ(failureStart(session, "substation_4"), 35.0);
}

TEST(Stagger, AClearAtTheTimeOfACommandActsInTheOrderWritten) {
    auto run = [](bool clear_first) {
        SessionDirectory directory;
        SessionOptions options;
        json command = staggeredFailure(5);
        command["t_start"] = 10;
        const json clear = {{"t_start", 10}, {"command", "clear_network_contingencies"}};
        options.scenario_text = (clear_first ? json::array({clear, command}) : json::array({command, clear})).dump();
        Session session(directory, options);
        session.run(40);
        return std::vector<double>{failureStart(session, "ARP_1"), failureStart(session, "ARP_2"), linkFailureStart(session, "substation_1", "ARP_1")};
    };
    // Cleared, then started: the command runs in full
    EXPECT_EQ(run(true), (std::vector<double>{10.0, 15.0, 20.0}));
    // Started, then cleared: the first element lost its pattern, the others never got it
    EXPECT_EQ(run(false), (std::vector<double>{-1.0, -1.0, -1.0}));
}

TEST(Stagger, ALiveClearCancelsACommandOfTheFile) {
    SessionDirectory directory;
    SessionOptions options;
    json command = staggeredFailure(5);
    command["t_start"] = 10;
    options.scenario_text = json::array({command}).dump();
    Session session(directory, options);
    session.run(16);
    EXPECT_EQ(failureStart(session, "ARP_2"), 15.0);
    ASSERT_EQ(session.sendLive({{"command", "clear_network_contingencies"}}).at("status"), "OK");
    session.run(40);
    EXPECT_EQ(linkFailureStart(session, "substation_1", "ARP_1"), -1.0);
}

TEST(Stagger, TheFileCheckTakesEachElementAtItsOwnTime) {
    // substation_1 has no queue until t = 20. The staggered pattern reaches it at t = 25: the file is valid. With the
    // elements in the other order it reaches it at t = 10, before its queue.
    const std::string queue = R"({"t_start": 20, "command": "change_network_characteristics", "nodes": ["substation_1"], "links": [],
        "delay_function": {"type": "queue", "service_time": {"type": "fixed", "value": 0.001}}})";
    auto pattern = [](const char* nodes) {
        return std::string(R"({"t_start": 10, "command": "change_network_characteristics", "stagger": 15, "links": [], "nodes": )") + nodes +
               R"(, "delay_function": {"type": "pattern", "pattern": "latency", "extra_delay": 0.2, "duration": 20}})";
    };
    json network = smallNetwork();
    network["nodes_characteristics"] = json::array({{{"node", "substation_2"}, {"delay_function", {{"type", "queue"}, {"service_time", {{"type", "fixed"}, {"value", 0.001}}}}}}});
    EXPECT_EQ(refusalAtLoad(fileOf({pattern(R"(["substation_2", "substation_1"])"), queue}), network), "");
    EXPECT_EQ(refusalAtLoad(fileOf({pattern(R"(["substation_1", "substation_2"])"), queue}), network),
              "Scenario file <file>: command 1 of 2 (\"change_network_characteristics\", t_start 10) is refused for node 'substation_1': "
              "Pattern 'latency' needs an element with a \"queue\" delay function");
}

TEST(Stagger, ALiveCommandGivesAtOnceWhatItsTimeHasComeFor) {
    SessionDirectory directory;
    Session session(directory, SessionOptions{});
    session.sendMeasurements("substation_3", 0.5, 20, 0.5);  // the clock follows the events
    session.run(20);
    const double sent = session.now();
    ASSERT_GT(sent, 15.0);
    json command = staggeredFailure(5);
    command["t_start"] = sent - 7;  // ranks at sent - 7, sent - 2 and sent + 3
    ASSERT_EQ(session.sendLive(command).at("status"), "OK");
    session.run(sent + 1);
    EXPECT_EQ(failureStart(session, "ARP_1"), sent);
    EXPECT_EQ(failureStart(session, "ARP_2"), sent);
    EXPECT_EQ(linkFailureStart(session, "substation_1", "ARP_1"), -1.0);
    session.run(sent + 10);
    EXPECT_EQ(linkFailureStart(session, "substation_1", "ARP_1"), sent + 3);
}

TEST(Stagger, LiveCommandsActInTheOrderReceivedWhenTheSimulationThreadTakesThemTogether) {
    // Both commands arrive from another thread before the simulation thread processes anything: the change starts
    // (ARP_1 is due), then the clear ends it on ARP_1 and stops it, so ARP_2 and the link get nothing.
    SessionDirectory directory;
    Session session(directory, SessionOptions{});
    session.sendMeasurement("substation_3", "tick", 10);
    session.run(10);
    ASSERT_EQ(session.sendLive(staggeredFailure(5)).at("status"), "OK");
    ASSERT_EQ(session.sendLive({{"command", "clear_network_contingencies"}}).at("status"), "OK");
    session.sendMeasurement("substation_3", "tick", 30);
    session.run(30);
    EXPECT_EQ(failureStart(session, "ARP_1"), -1.0);
    EXPECT_EQ(failureStart(session, "ARP_2"), -1.0);
    EXPECT_EQ(linkFailureStart(session, "substation_1", "ARP_1"), -1.0);

    // The other way round: the clear finds nothing, the change goes its way
    ASSERT_EQ(session.sendLive({{"command", "clear_network_contingencies"}}).at("status"), "OK");
    ASSERT_EQ(session.sendLive(staggeredFailure(5)).at("status"), "OK");
    session.sendMeasurement("substation_3", "tick", 50);
    session.run(50);
    EXPECT_EQ(failureStart(session, "ARP_1"), 30.0);
    EXPECT_EQ(failureStart(session, "ARP_2"), 35.0);
    EXPECT_EQ(linkFailureStart(session, "substation_1", "ARP_1"), 40.0);
}

TEST(Stagger, ALiveCommandReceivedWhileTheSimulationIsPausedStartsAtOnce) {
    // A paused simulation processes no event: the elements whose time has come are changed by the thread that
    // received the command, the others when the simulation goes on
    SessionDirectory directory;
    Session session(directory, SessionOptions{});
    session.sendMeasurement("substation_3", "tick", 10);
    session.run(10);
    Orchestrator::get().pause();
    json command = staggeredFailure(5);
    command["t_start"] = 8;  // ARP_1 at 8 s, ARP_2 at 13 s, the link at 18 s
    ASSERT_EQ(session.sendLive(command).at("status"), "OK");
    EXPECT_EQ(failureStart(session, "ARP_1"), 10.0);
    EXPECT_EQ(failureStart(session, "ARP_2"), -1.0);
    session.sendMeasurement("substation_3", "tick", 14);
    session.run(14);  // goes on
    EXPECT_EQ(failureStart(session, "ARP_2"), 13.0);
    // A clear received in a pause stops the change at once too
    Orchestrator::get().pause();
    ASSERT_EQ(session.sendLive({{"command", "clear_network_contingencies"}}).at("status"), "OK");
    EXPECT_EQ(failureStart(session, "ARP_2"), -1.0);
    session.sendMeasurement("substation_3", "tick", 30);
    session.run(30);
    EXPECT_EQ(linkFailureStart(session, "substation_1", "ARP_1"), -1.0);
}

namespace {

const std::vector<std::string> kStaggeredNodes = {"substation_1", "substation_2", "substation_3", "substation_4"};

/** A failure of 40 s on the four substations, at 10, 25, 40 and 55 s. */
json staggeredOverARestart() {
    return {{"t_start", 10}, {"command", "change_network_characteristics"}, {"nodes", kStaggeredNodes}, {"links", json::array()},
            {"stagger", 15}, {"drop_function", {{"type", "pattern"}, {"pattern", "failure"}, {"duration", 40}}}};
}

json statesOfTheStaggeredNodes(Session& session) {
    json all = json::array();
    for (const auto& node : kStaggeredNodes) all.push_back(session.model().getNodeState(node));
    return all;
}

/**
 * The states of the four substations at 60 s in a session that ran without interruption, and in one restarted at 30 s
 * from the dump of a first run, with the same scenario file.
 */
std::pair<json, json> withoutAndWithARestart(const json& file) {
    forgetDumps();
    SessionOptions options;
    options.scenario_text = file.dump();
    options.dump_period = 30;
    SessionDirectory directory;
    std::pair<json, json> states;
    {
        Session session(directory, options);
        session.run(60);
        states.first = statesOfTheStaggeredNodes(session);
    }
    {
        Session restarted(directory, options, 30.0);
        restarted.run(60);
        states.second = statesOfTheStaggeredNodes(restarted);
    }
    forgetDumps();
    return states;
}

std::vector<double> failureStarts(const json& states) {
    std::vector<double> starts;
    for (const auto& state : states) starts.push_back(state.contains("drop_function") ? state.at("drop_function").value("from", -1.0) : -1.0);
    return starts;
}

}  // namespace

TEST(Stagger, ACommandOfTheFileGoesOnInASessionRestartedFromADump) {
    // The scenario handler is not part of a dump: a restarted session reads the scenario file again. The elements
    // that got the change before the restart keep what the dump holds, the others get it at their times.
    const auto states = withoutAndWithARestart(json::array({staggeredOverARestart()}));
    EXPECT_EQ(failureStarts(states.first), (std::vector<double>{10.0, 25.0, 40.0, 55.0}));
    EXPECT_EQ(states.second, states.first);
}

TEST(Stagger, AClearOfTheFileBeforeTheRestartHasStoppedTheCommand) {
    const json clear_at_27 = {{"t_start", 27}, {"command", "clear_network_contingencies"}};
    auto states = withoutAndWithARestart(json::array({staggeredOverARestart(), clear_at_27}));
    EXPECT_EQ(failureStarts(states.first), (std::vector<double>{-1.0, -1.0, -1.0, -1.0}));
    EXPECT_EQ(states.second, states.first);

    // A clear at the time of the command and written before it stops nothing, with or without a restart
    const json clear_at_10 = {{"t_start", 10}, {"command", "clear_network_contingencies"}};
    states = withoutAndWithARestart(json::array({clear_at_10, staggeredOverARestart()}));
    EXPECT_EQ(failureStarts(states.first), (std::vector<double>{10.0, 25.0, 40.0, 55.0}));
    EXPECT_EQ(states.second, states.first);
    // Written after it, it stops it
    states = withoutAndWithARestart(json::array({staggeredOverARestart(), clear_at_10}));
    EXPECT_EQ(failureStarts(states.first), (std::vector<double>{-1.0, -1.0, -1.0, -1.0}));
    EXPECT_EQ(states.second, states.first);
}

TEST(Stagger, AClearAfterTheRestartStopsACommandThatStartedBeforeIt) {
    forgetDumps();
    SessionOptions options;
    options.scenario_text = json::array({staggeredOverARestart()}).dump();
    options.dump_period = 30;
    SessionDirectory directory;
    {
        Session session(directory, options);
        session.run(35);
    }
    Session restarted(directory, options, 30.0);
    restarted.run(45);
    EXPECT_EQ(failureStart(restarted, "substation_3"), 40.0);
    ASSERT_EQ(restarted.sendLive({{"command", "clear_network_contingencies"}}).at("status"), "OK");
    restarted.run(70);
    EXPECT_EQ(failureStart(restarted, "substation_4"), -1.0);
    forgetDumps();
}

TEST(Stagger, AClearJustAfterTheRestartStopsACommandWhoseElementsOfTheSessionHaveNotCome) {
    // The elements of before the restart count: the command is in progress
    forgetDumps();
    SessionOptions options;
    options.scenario_text = json::array({staggeredOverARestart()}).dump();
    options.dump_period = 30;
    SessionDirectory directory;
    {
        Session session(directory, options);
        session.run(35);
    }
    Session restarted(directory, options, 30.0);
    restarted.run(33);
    ASSERT_EQ(restarted.sendLive({{"command", "clear_network_contingencies"}}).at("status"), "OK");
    restarted.run(70);
    EXPECT_EQ(failureStart(restarted, "substation_3"), -1.0);
    EXPECT_EQ(failureStart(restarted, "substation_4"), -1.0);
    forgetDumps();
}

TEST(Stagger, WhatWasSentLiveIsNotKnownToASessionRestartedFromADump) {
    // The limits of a handler that is not part of the dump. A staggered change sent live does not go on:
    forgetDumps();
    SessionOptions options;
    options.dump_period = 30;
    {
        SessionDirectory directory;
        double sent = 0;
        {
            Session session(directory, options);
            session.sendMeasurements("substation_1", 0.5, 8, 0.5);
            session.run(8);
            sent = session.now();
            json live = staggeredOverARestart();  // at sent, sent + 15, sent + 30 and sent + 45
            live.erase("t_start");
            ASSERT_EQ(session.sendLive(live).at("status"), "OK");
            session.run(35);
            EXPECT_EQ(failureStart(session, "substation_2"), sent + 15);
        }
        Session restarted(directory, options, 30.0);
        restarted.run(70);
        EXPECT_EQ(failureStart(restarted, "substation_2"), sent + 15);  // from the dump
        EXPECT_EQ(failureStart(restarted, "substation_3"), -1.0);
        EXPECT_EQ(failureStart(restarted, "substation_4"), -1.0);
    }
    // And a change of the file that a live clear stopped before the dump goes on:
    forgetDumps();
    options.scenario_text = json::array({staggeredOverARestart()}).dump();
    SessionDirectory directory;
    {
        Session session(directory, options);
        session.run(27);
        ASSERT_EQ(session.sendLive({{"command", "clear_network_contingencies"}}).at("status"), "OK");
        session.run(45);
        EXPECT_EQ(failureStart(session, "substation_3"), -1.0);  // stopped
    }
    Session restarted(directory, options, 30.0);
    restarted.run(45);
    EXPECT_EQ(failureStart(restarted, "substation_3"), 40.0);
    forgetDumps();
}

TEST(Stagger, ALiveCommandWhoseTimeIsBeforeTheStartOfTheSessionActsAsOneWhoseTimeIsPast) {
    // "It got it before the dump" holds for the commands of the scenario file. A live command is new to the session:
    // the elements whose time has come get the functions at once, the others at their times.
    forgetDumps();
    SessionDirectory directory;
    SessionOptions options;
    options.dump_period = 30;
    {
        Session first(directory, options);
        first.run(35);
    }
    Session restarted(directory, options, 30.0);
    restarted.sendMeasurement("substation_1", "tick", 50);
    restarted.run(50);
    ASSERT_EQ(restarted.now(), 50.0);

    json staggered = staggeredOverARestart();  // a failure of 40 s on the four substations
    staggered["t_start"] = 20;                 // at 20, 35, 50 and 65 s
    EXPECT_EQ(restarted.sendLive(staggered).at("status"), "OK");
    restarted.sendMeasurement("substation_1", "tick", 70);
    restarted.run(70);
    EXPECT_EQ(failureStarts(statesOfTheStaggeredNodes(restarted)), (std::vector<double>{50.0, 50.0, 50.0, 65.0}));

    // The same without a stagger: every element at once
    json plain = {{"t_start", 20}, {"command", "change_network_characteristics"}, {"nodes", json::array({"ARP_1", "ARP_2"})},
                  {"drop_function", {{"type", "pattern"}, {"pattern", "failure"}, {"duration", 40}}}};
    EXPECT_EQ(restarted.sendLive(plain).at("status"), "OK");
    restarted.sendMeasurement("substation_1", "tick", 71);
    restarted.run(71);
    EXPECT_EQ(failureStart(restarted, "ARP_1"), 70.0);
    EXPECT_EQ(failureStart(restarted, "ARP_2"), 70.0);

    // And a clear
    EXPECT_EQ(restarted.sendLive({{"t_start", 20}, {"command", "clear_network_contingencies"}}).at("status"), "OK");
    restarted.sendMeasurement("substation_1", "tick", 72);
    restarted.run(72);
    EXPECT_EQ(failureStart(restarted, "ARP_1"), -1.0);
    EXPECT_EQ(failureStarts(statesOfTheStaggeredNodes(restarted)), (std::vector<double>{-1.0, -1.0, -1.0, -1.0}));

    // A command that does not change the network keeps its rule: before the start time, it is not applied
    const json reply = restarted.sendLive({{"t_start", 20}, {"command", "pause"}});
    EXPECT_EQ(reply.at("status"), "Skipping scenario command scheduled for time 20, which is before start time 30");
    EXPECT_FALSE(Orchestrator::get().isPaused());
    forgetDumps();
}

// --- A session restarted at the instant of a command ----------------------------------------------------------------------

namespace {

/** What a run shows of the four substations: the messages they sent after 30 s as the SCADA received them, and their states at 60 s. */
struct Outcome {
    std::vector<Reception> receptions;
    json states;
    bool operator==(const Outcome&) const = default;
};

Outcome outcomeOf(Session& session) {
    for (const auto& node : kStaggeredNodes) session.sendMeasurements(node, 30.25, 60, 0.25);
    session.run(60);
    return {session.receptions(), statesOfTheStaggeredNodes(session)};
}

/**
 * A run without interruption, and one restarted from the dump of 30 s, with the same scenario file. The dump of an
 * instant holds the changes of that instant: the dump is taken after the other events of its time.
 */
std::pair<Outcome, Outcome> continuousAndRestartedAt30(const json& file) {
    forgetDumps();
    SessionOptions options;
    options.scenario_text = file.dump();
    options.dump_period = 30;
    SessionDirectory directory;
    std::pair<Outcome, Outcome> outcomes;
    {
        Session session(directory, options);
        outcomes.first = outcomeOf(session);
    }
    {
        Session restarted(directory, options, 30.0);
        outcomes.second = outcomeOf(restarted);
    }
    forgetDumps();
    return outcomes;
}

/** Loss, and 10 added to every value: applied twice, the values gain 20 and the loss is laid over itself. */
json lossAndFalsifiedValues() {
    return {{"drop_function", {{"type", "pattern"}, {"pattern", "packet_loss"}, {"rate", 0.5}, {"duration", 40}}},
            {"corruption_functions", json::array({{{"type", "pattern"}, {"pattern", "falsified_values"}, {"bias", 10.0}, {"duration", 40}}})}};
}

std::vector<double> valuesOf(const Outcome& outcome, const std::string& source) {
    std::vector<double> values;
    for (const auto& reception : outcome.receptions) {
        if (reception.id.rfind(source + "#", 0) == 0) values.push_back(reception.value);
    }
    return values;
}

}  // namespace

TEST(Restart, ACommandOfTheFileAtTheInstantOfTheDumpIsNotAppliedAgain) {
    json command = lossAndFalsifiedValues();
    command.update({{"t_start", 30}, {"command", "change_network_characteristics"}, {"nodes", json::array({"substation_3"})}, {"links", json::array()}});
    const auto [continuous, restarted] = continuousAndRestartedAt30(json::array({command}));
    const std::vector<double> values = valuesOf(continuous, "substation_3");
    ASSERT_GT(values.size(), 20u);
    ASSERT_LT(values.size(), 100u);  // the loss acted (119 sent)
    for (double value : values) EXPECT_EQ(value, 11.0);
    EXPECT_FALSE(continuous.states[2].at("drop_function").contains("base")) << continuous.states[2].dump();
    EXPECT_EQ(restarted.states, continuous.states);
    EXPECT_EQ(restarted.receptions, continuous.receptions);
}

TEST(Restart, AnElementOfAStaggeredChangeAtTheInstantOfTheDumpIsNotChangedAgain) {
    json command = lossAndFalsifiedValues();  // 10, 20, 30 and 40 s
    command.update({{"t_start", 10}, {"command", "change_network_characteristics"}, {"nodes", kStaggeredNodes}, {"links", json::array()}, {"stagger", 10}});
    const auto [continuous, restarted] = continuousAndRestartedAt30(json::array({command}));
    for (double value : valuesOf(continuous, "substation_3")) EXPECT_EQ(value, 11.0);
    EXPECT_GT(valuesOf(continuous, "substation_4").size(), 20u);
    EXPECT_EQ(continuous.states[3].at("drop_function").at("from"), 40.0);  // the element after the restart got it at its time
    EXPECT_EQ(restarted.states, continuous.states);
    EXPECT_EQ(restarted.receptions, continuous.receptions);
}

TEST(Restart, AClearAtTheInstantOfTheDumpAndWhatFollowsItAtThatInstantAreNotAppliedAgain) {
    // At 30 s, in the order written: a clear, which ends the loss of substation_1 and stops the staggered change that
    // reached substation_2 at 25 s, then a change of substation_3. The dump of 30 s holds all of it.
    json first = {{"t_start", 10}, {"command", "change_network_characteristics"}, {"nodes", json::array({"substation_1"})}, {"links", json::array()},
                  {"drop_function", {{"type", "pattern"}, {"pattern", "packet_loss"}, {"rate", 0.5}, {"duration", 100}}}};
    json staggered = {{"t_start", 25}, {"command", "change_network_characteristics"}, {"nodes", json::array({"substation_2", "substation_4"})},
                      {"links", json::array()}, {"stagger", 10}, {"drop_function", {{"type", "pattern"}, {"pattern", "failure"}, {"duration", 100}}}};
    const json clear = {{"t_start", 30}, {"command", "clear_network_contingencies"}};
    json after = lossAndFalsifiedValues();
    after.update({{"t_start", 30}, {"command", "change_network_characteristics"}, {"nodes", json::array({"substation_3"})}, {"links", json::array()}});
    const auto [continuous, restarted] = continuousAndRestartedAt30(json::array({first, staggered, clear, after}));
    EXPECT_EQ(valuesOf(continuous, "substation_1").size(), 119u);   // its loss was cleared
    EXPECT_EQ(valuesOf(continuous, "substation_2").size(), 119u);
    EXPECT_EQ(valuesOf(continuous, "substation_4").size(), 119u);   // the staggered change never reached it
    for (double value : valuesOf(continuous, "substation_3")) EXPECT_EQ(value, 11.0);
    EXPECT_EQ(restarted.states, continuous.states);
    EXPECT_EQ(restarted.receptions, continuous.receptions);
}

TEST(Restart, AStaggeredChangeThatAClearStoppedAtItsFirstInstantWhichIsThatOfTheDumpStaysStopped) {
    // At 30 s: substation_2 gets the failure, then the clear ends it and stops the change, so substation_4 is never
    // reached. Written the other way round, the clear finds nothing in progress and the change goes on.
    json staggered = {{"t_start", 30}, {"command", "change_network_characteristics"}, {"nodes", json::array({"substation_2", "substation_4"})},
                      {"links", json::array()}, {"stagger", 10}, {"drop_function", {{"type", "pattern"}, {"pattern", "failure"}, {"duration", 100}}}};
    const json clear = {{"t_start", 30}, {"command", "clear_network_contingencies"}};
    {
        const auto [continuous, restarted] = continuousAndRestartedAt30(json::array({staggered, clear}));
        EXPECT_EQ(valuesOf(continuous, "substation_4").size(), 119u);
        EXPECT_EQ(valuesOf(continuous, "substation_2").size(), 119u);
        EXPECT_EQ(restarted.states, continuous.states);
        EXPECT_EQ(restarted.receptions, continuous.receptions);
    }
    {
        const auto [continuous, restarted] = continuousAndRestartedAt30(json::array({clear, staggered}));
        EXPECT_EQ(valuesOf(continuous, "substation_2").size(), 0u);
        EXPECT_EQ(continuous.states[3].at("drop_function").at("from"), 40.0);
        EXPECT_EQ(restarted.states, continuous.states);
        EXPECT_EQ(restarted.receptions, continuous.receptions);
    }
}

TEST(Restart, ACommandSentLiveAtTheStartOfARestartedSessionIsApplied) {
    // What the dump holds is what the scenario file did: a live command is new to the session, whatever its time
    forgetDumps();
    SessionDirectory directory;
    SessionOptions options;
    options.dump_period = 30;
    {
        Session first(directory, options);
        first.run(35);
    }
    Session restarted(directory, options, 30.0);
    ASSERT_EQ(restarted.now(), 30.0);
    json staggered = staggeredFailure(5);
    json plain = {{"command", "change_network_characteristics"}, {"nodes", json::array({"substation_3"})},
                  {"drop_function", {{"type", "pattern"}, {"pattern", "failure"}, {"duration", 3}}}};
    EXPECT_EQ(restarted.sendLive(plain).at("status"), "OK");
    EXPECT_EQ(restarted.sendLive(staggered).at("status"), "OK");
    restarted.sendMeasurement("substation_1", "tick", 36);
    restarted.run(36);
    EXPECT_EQ(failureStart(restarted, "substation_3"), 30.0);
    EXPECT_EQ(failureStart(restarted, "ARP_1"), 30.0);
    EXPECT_EQ(failureStart(restarted, "ARP_2"), 35.0);
    forgetDumps();
}

TEST(Restart, WhatTheDumpHoldsIsNotCheckedAndWhatFollowsItIs) {
    // The file of the restarted session differs from the one that made the dumps, so that the check has something
    // to refuse: a node that does not exist, as a plain command and as the second element of a staggered one.
    forgetDumps();
    SessionDirectory directory;
    SessionOptions options;
    options.dump_period = 20;
    {
        Session first(directory, options);
        first.run(45);
    }
    const std::string failure = R"("drop_function": {"type": "pattern", "pattern": "failure", "duration": 5}})";
    const std::string plain = R"({"t_start": 40, "command": "change_network_characteristics", "nodes": ["ARP_7"], "links": [], )" + failure;
    const std::string staggered = R"({"t_start": 30, "stagger": 10, "command": "change_network_characteristics",
                                      "nodes": ["ARP_1", "ARP_7", "ARP_2"], "links": [], )" + failure;
    const std::string malformed = R"({"t_start": 40, "command": "change_network_characteristics", "nodes": [7]})";
    options.scenario_text = fileOf({plain, staggered, malformed});
    {
        Session restarted(directory, options, 40.0);  // ARP_7 at 40 s both times: the instant of the dump
        restarted.run(60);
        EXPECT_EQ(failureStart(restarted, "ARP_2"), 50.0);
    }
    for (const auto& [command, place] : std::vector<std::pair<std::string, std::string>>{
             {plain, "command 1 of 1 (\"change_network_characteristics\", t_start 40) is refused for node 'ARP_7': ARP_7 does not exist"},
             {staggered, "command 1 of 1 (\"change_network_characteristics\", t_start 30) is refused for node 'ARP_7': ARP_7 does not exist"},
             {malformed, "command 1 of 1 (\"change_network_characteristics\", t_start 40) is refused: nodes[0]: a node is given by its name"}}) {
        options.scenario_text = fileOf({command});
        try {
            Session restarted(directory, options, 20.0);  // 40 s is in the session
            ADD_FAILURE() << "the file loaded";
        } catch (const std::invalid_argument& e) {
            EXPECT_TRUE(contains(e.what(), place)) << e.what();
        }
    }
    forgetDumps();
    // A session that starts from no dump applies the commands of its start time, and checks them
    EXPECT_TRUE(contains(refusalAtLoad(fileOf({R"({"t_start": 0, "command": "change_network_characteristics", "nodes": ["ARP_7"], "links": [], )" + failure})),
                         "is refused for node 'ARP_7': ARP_7 does not exist"));
}

TEST(Restart, ACommandOfTheFileAtTheStartOfASessionThatStartsFromNoDumpIsApplied) {
    SessionDirectory directory;
    SessionOptions options;
    json command = lossAndFalsifiedValues();
    command.update({{"t_start", 0}, {"command", "change_network_characteristics"}, {"nodes", json::array({"substation_3", "substation_4"})},
                    {"links", json::array()}, {"stagger", 5}});
    options.scenario_text = json::array({command, {{"t_start", 0}, {"command", "change_network_characteristics"}, {"nodes", json::array({"substation_1"})},
                                                    {"drop_function", {{"type", "pattern"}, {"pattern", "failure"}, {"duration", 5}}}}}).dump();
    Session session(directory, options);
    EXPECT_EQ(failureStart(session, "substation_1"), 0.0);
    EXPECT_EQ(session.model().getNodeState("substation_3").at("drop_function").at("from"), 0.0);
    session.run(10);
    EXPECT_EQ(session.model().getNodeState("substation_4").at("drop_function").at("from"), 5.0);
}

// --- Reply of the interfaces that receive commands (Game Master and HMI topics) ---------------------------------------------

TEST(CommandReply, IsWrittenIndentedWhenItFitsTheLargestMessageOfTheServer) {
    const json reply = {{"status", "OK"}, {"reply", {{"time", 12.5}, {"state", {{"available", true}}}}}};
    EXPECT_EQ(command_reply::textOf(reply, 1024 * 1024).sent, reply.dump(4));
    EXPECT_EQ(command_reply::textOf(reply, static_cast<int64_t>(reply.dump(4).size())).sent, reply.dump(4));
    // A connection that does not know the limit of its server: as before
    EXPECT_EQ(command_reply::textOf(reply, 0).sent, reply.dump(4));
    EXPECT_EQ(command_reply::textOf(reply, -1).sent, reply.dump(4));
}

TEST(CommandReply, IsWrittenCompactWhenTheIndentedTextDoesNotFit) {
    json nodes = json::array();
    for (int i = 0; i < 100; i++) nodes.push_back({{"node", "substation_" + std::to_string(i)}, {"state", {{"available", true}}}});
    const json reply = {{"status", "OK"}, {"reply", {{"time", 12.5}, {"nodes", nodes}, {"links", json::array()}}}};
    const int64_t limit = static_cast<int64_t>(reply.dump(4).size()) - 1;
    ASSERT_LT(static_cast<int64_t>(reply.dump().size()), limit);
    const std::string text = command_reply::textOf(reply, limit).sent;
    EXPECT_EQ(text, reply.dump());
    EXPECT_EQ(json::parse(text), reply);  // the same reply
}

TEST(CommandReply, IsARefusalWhenEvenTheCompactTextDoesNotFit) {
    json nodes = json::array();
    for (int i = 0; i < 100; i++) nodes.push_back({{"node", "substation_" + std::to_string(i)}, {"state", {{"available", true}}}});
    const json reply = {{"status", "OK"}, {"reply", {{"time", 12.5}, {"nodes", nodes}, {"links", json::array()}}}};
    const int64_t limit = static_cast<int64_t>(reply.dump().size()) - 1;
    const json refusal = json::parse(command_reply::textOf(reply, limit).sent);
    EXPECT_EQ(refusal.at("status"), "The reply takes " + std::to_string(reply.dump().size()) + " bytes and the NATS server accepts messages of " +
                                        std::to_string(limit) + " bytes at most: ask for fewer elements in one command");
    EXPECT_FALSE(refusal.contains("reply"));
}

TEST(CommandReply, TheLogAtInfoLevelHasTheStatusOfAReplyThatCarriesDataAndNotTheData) {
    // The state of one element or of five hundred: sent to the client in full, named in the log by its size
    for (const json& data : {json{{"time", 12.5}, {"state", {{"available", true}}}}, json::array({"ARP_1", "ARP_2"})}) {
        const json reply = {{"status", "OK"}, {"reply", data}};
        const command_reply::Text text = command_reply::textOf(reply, 1024 * 1024);
        EXPECT_EQ(text.sent, reply.dump(4));
        EXPECT_EQ(text.logged, "status \"OK\" and " + std::to_string(reply.dump(4).size()) + " bytes of data");
    }
}

TEST(CommandReply, TheLogAtInfoLevelHasTheWholeOfAReplyWithoutData) {
    // A status alone, a refusal, a single value: as the client gets them
    for (const json& reply : {json{{"status", "OK"}}, json{{"status", "Pattern 'ddos': unknown parameter 'intensty' (delay, duration, intensity, ramp, recovery)"}},
                              json{{"status", "OK"}, {"reply", "session_1"}}, json{{"status", "OK"}, {"reply", 1765880000.5}}}) {
        const command_reply::Text text = command_reply::textOf(reply, 1024 * 1024);
        EXPECT_EQ(text.sent, reply.dump(4));
        EXPECT_EQ(text.logged, text.sent);
    }
    // The refusal sent in place of a reply that does not fit is logged as sent
    json nodes = json::array();
    for (int i = 0; i < 100; i++) nodes.push_back({{"node", "substation_" + std::to_string(i)}, {"state", {{"available", true}}}});
    const json reply = {{"status", "OK"}, {"reply", {{"time", 12.5}, {"nodes", nodes}, {"links", json::array()}}}};
    const command_reply::Text text = command_reply::textOf(reply, 500);
    EXPECT_TRUE(contains(text.sent, "ask for fewer elements in one command"));
    EXPECT_EQ(text.logged, text.sent);
}

// --- Backup paths -----------------------------------------------------------------------------------------------------------

namespace {

/** The link from ARP_1 to the SCADA gets a backup with a delay of 0.3 s and a switchover of 2 s at 't_start'. */
std::string backupCommand(double t_start) {
    return R"({"t_start": )" + std::to_string(t_start) + R"(, "command": "change_network_characteristics", "links": [{"from": "ARP_1", "to": "SCADA"}],
        "backup": {"switchover": 2, "delay_function": {"type": "fixed", "delay": 0.3}}})";
}

/** For each measurement of substation_1, in the order sent: P on the primary, B on the backup, L lost. */
std::string pathsOf(const Session& session, double from, double to, double step) {
    std::string paths;
    const auto receptions = session.receptionsOf("substation_1");
    int index = 0;
    for (double time = from; time < to; time = from + (++index) * step) {
        const std::string id = "substation_1#" + std::to_string(index);
        auto it = std::find_if(receptions.begin(), receptions.end(), [&id](const Reception& r) { return r.id == id; });
        if (it == receptions.end()) paths += 'L';
        else paths += it->time_received - it->time_sent > 0.3 ? 'B' : 'P';
    }
    return paths;
}

}  // namespace

TEST(BackupPathCommands, AFailureOfTheScenarioFileIsReroutedAtItsTime) {
    SessionDirectory directory;
    SessionOptions options;
    options.scenario_text = fileOf({backupCommand(1),
        R"({"t_start": 10, "command": "change_network_characteristics", "links": [{"from": "ARP_1", "to": "SCADA"}],
            "drop_function": {"type": "pattern", "pattern": "failure", "duration": 10}})"});
    Session session(directory, options);
    session.sendMeasurements("substation_1", 0.25, 30, 0.5);
    session.run(40);
    // Sent from 0.25 every 0.5 s: 20 before the failure, 4 in the switchover, 16 carried by the backup, then back
    EXPECT_EQ(pathsOf(session, 0.25, 30, 0.5), std::string(20, 'P') + std::string(4, 'L') + std::string(16, 'B') + std::string(20, 'P'));
}

TEST(BackupPathCommands, AStaggeredFailureFailsOverEachElementFromItsOwnStart) {
    SessionDirectory directory;
    SessionOptions options;
    options.scenario_text = fileOf({R"({"t_start": 1, "command": "change_network_characteristics",
            "links": [{"from": "ARP_1", "to": "SCADA"}, {"from": "ARP_2", "to": "SCADA"}],
            "backup": {"switchover": 2, "delay_function": {"type": "fixed", "delay": 0.3}}})",
        R"({"t_start": 10, "stagger": 5, "command": "change_network_characteristics",
            "links": [{"from": "ARP_1", "to": "SCADA"}, {"from": "ARP_2", "to": "SCADA"}],
            "drop_function": {"type": "pattern", "pattern": "failure", "duration": 10}})"});
    Session session(directory, options);
    session.run(11);
    EXPECT_EQ(session.model().getLinkState("ARP_1", "SCADA").at("backup").at("carries_from"), 12.0);
    EXPECT_FALSE(session.model().getLinkState("ARP_2", "SCADA").at("backup").contains("carries_from"));
    session.run(13);
    EXPECT_TRUE(session.model().getLinkState("ARP_1", "SCADA").at("available"));
    EXPECT_EQ(session.model().getLinkState("ARP_1", "SCADA").at("backup").at("carrying"), true);
    session.run(16);
    EXPECT_EQ(session.model().getLinkState("ARP_2", "SCADA").at("backup").at("carries_from"), 17.0);
}

TEST(BackupPathCommands, LiveCommandsCreateChangeAndRemoveTheBackup) {
    SessionDirectory directory;
    Session session(directory, SessionOptions{});
    session.run(2);
    const json link = linkBetween("ARP_1", "SCADA");
    // A live command acts at the next event of the simulation
    const auto change = [&](const json& block) {
        json reply = session.sendLive({{"command", "change_network_characteristics"}, {"links", json::array({link})}, {"backup", block}});
        session.run(session.now() + 0.5);
        return reply;
    };
    // Without a backup, a block without switchover is refused with what to write
    const json refused = change({{"delay_function", {{"type", "fixed"}, {"delay", 0.3}}}});
    EXPECT_TRUE(contains(refused.at("status").get<std::string>(), "switchover")) << refused.dump();
    ASSERT_EQ(change({{"switchover", 2}, {"delay_function", {{"type", "fixed"}, {"delay", 0.3}}}}).at("status"), "OK");
    ASSERT_EQ(change({{"switchover", 4}}).at("status"), "OK");
    json read = session.sendLive({{"command", "get_link_characteristics"}, {"link", link}});
    EXPECT_EQ(read.at("reply").at("backup"), (json{{"switchover", 4.0}, {"delay_function", {{"type", "fixed"}, {"delay", 0.3}}}}));
    // A pattern on the backup, then the clear of the whole network
    ASSERT_EQ(change({{"drop_function", {{"type", "pattern"}, {"pattern", "failure"}}}}).at("status"), "OK");
    EXPECT_EQ(session.model().getLinkState("ARP_1", "SCADA").at("backup").at("available"), false);
    ASSERT_EQ(session.sendLive({{"command", "clear_network_contingencies"}}).at("status"), "OK");
    session.run(session.now() + 0.5);
    EXPECT_EQ(session.model().getLinkState("ARP_1", "SCADA").at("backup").at("available"), true);
    EXPECT_FALSE(session.model().getLinkConfig("ARP_1", "SCADA").at("backup").contains("drop_function"));
    // Removed
    ASSERT_EQ(change(nullptr).at("status"), "OK");
    EXPECT_FALSE(session.model().getLinkConfig("ARP_1", "SCADA").contains("backup"));
}

TEST(ScenarioFile, ABackupIsCheckedAtLoad) {
    const std::string refusal = refusalAtLoad(fileOf({R"({"t_start": 10, "command": "change_network_characteristics", "links": [{"from": "ARP_1", "to": "SCADA"}],
            "backup": {"switchover": -1}})"}));
    EXPECT_TRUE(contains(refusal, "command 1 of 1")) << refusal;
    EXPECT_TRUE(contains(refusal, "switchover")) << refusal;
    // A block without switchover is accepted once the file gave the link a backup before it, not without
    const std::string pattern_on_backup = R"({"t_start": 20, "command": "change_network_characteristics", "links": [{"from": "ARP_1", "to": "SCADA"}],
            "backup": {"drop_function": {"type": "pattern", "pattern": "failure", "duration": 5}}})";
    EXPECT_EQ(refusalAtLoad(fileOf({pattern_on_backup, backupCommand(10)})), "");
    EXPECT_TRUE(contains(refusalAtLoad(fileOf({pattern_on_backup})), "switchover"));
    // A queue pattern on a backup that has no queue
    const std::string latency = R"({"t_start": 20, "command": "change_network_characteristics", "links": [{"from": "ARP_1", "to": "SCADA"}],
            "backup": {"delay_function": {"type": "pattern", "pattern": "latency", "extra_delay": 0.1}}})";
    EXPECT_TRUE(contains(refusalAtLoad(fileOf({backupCommand(10), latency})), "queue"));
    // The removal of the backup is followed
    const std::string removal = R"({"t_start": 15, "command": "change_network_characteristics", "links": [{"from": "ARP_1", "to": "SCADA"}], "backup": null})";
    EXPECT_TRUE(contains(refusalAtLoad(fileOf({backupCommand(10), removal, pattern_on_backup})), "switchover"));
}

// --- get_integrity_record ------------------------------------------------------------------------------------------------

namespace {

// substation_1 falsifies its values in a way that only the verification of their protection detects; ARP_1 verifies it
void falsifyAndCheck(Session& session) {
    const json falsified = session.sendLive({{"command", "change_network_characteristics"}, {"nodes", json::array()},
                                             {"links", json::array({linkBetween("substation_1", "ARP_1")})},
                                             {"corruption_functions", json::array({{{"type", "bias"}, {"value", 5.0}, {"credibility", "non_credible"}}})}});
    ASSERT_EQ(falsified.at("status"), "OK") << falsified.dump();
    const json checked = session.sendLive({{"command", "change_network_characteristics"}, {"nodes", json::array({"ARP_1"})}, {"links", json::array()},
                                           {"corruption_functions", json::array({{{"type", "integrity_check"}}})}});
    ASSERT_EQ(checked.at("status"), "OK") << checked.dump();
}

}  // namespace

TEST(IntegrityRecordCommand, TheRecordOfEachPairPerSecond) {
    SessionDirectory directory;
    Session session(directory, SessionOptions{});
    const json empty = session.sendLive({{"command", "get_integrity_record"}});
    ASSERT_EQ(empty.at("status"), "OK") << empty.dump();
    EXPECT_TRUE(empty.at("reply").at("sources").empty());
    EXPECT_TRUE(empty.at("reply").at("from").is_null());

    falsifyAndCheck(session);
    for (int i = 0; i < 9; i++) {
        session.sendMeasurement("substation_1", "S1_" + std::to_string(i), 1.25 + i, "substation_1");
        session.sendMeasurement("substation_3", "S3_" + std::to_string(i), 1.25 + i, "substation_3");
    }
    session.run(12);
    EXPECT_EQ(session.receptions().size(), 9u);  // those of substation_3

    const json reply = session.sendLive({{"command", "get_integrity_record"}, {"sources", json::array({"substation_1", "substation_3"})}, {"from", 3}, {"to", 5}});
    ASSERT_EQ(reply.at("status"), "OK") << reply.dump();
    const json& body = reply.at("reply");
    EXPECT_EQ(body.at("time"), session.now());
    EXPECT_EQ(body.at("from"), 3);
    EXPECT_EQ(body.at("to"), 5);
    EXPECT_EQ(body.at("overflow"), 0);
    ASSERT_EQ(body.at("sources").size(), 1u);  // substation_3 has nothing recorded
    EXPECT_EQ(body.at("sources")[0].at("source"), "substation_1");
    EXPECT_EQ(body.at("sources")[0].at("destination"), "SCADA");
    EXPECT_EQ(body.at("sources")[0].at("seconds"), json::parse("[[3, 1, 0, 0, 0, 0, 0], [4, 1, 0, 0, 0, 0, 0], [5, 1, 0, 0, 0, 0, 0]]"));
    EXPECT_EQ(body.at("sources")[0].at("rejected_at"), json::parse(R"({"ARP_1": 3})"));

    // Every pair, every second kept
    const json all = session.sendLive({{"command", "get_integrity_record"}, {"sources", json::array()}});
    ASSERT_EQ(all.at("status"), "OK") << all.dump();
    EXPECT_EQ(all.at("reply").at("from"), 9 - 119);
    EXPECT_EQ(all.at("reply").at("to"), 9);
    EXPECT_EQ(all.at("reply").at("sources")[0].at("seconds").size(), 9u);
    EXPECT_EQ(all.at("reply").at("sources")[0].at("rejected_at"), json::parse(R"({"ARP_1": 9})"));

    // A source asked twice is returned once
    const json twice = session.sendLive({{"command", "get_integrity_record"}, {"sources", json::array({"substation_1", "substation_1"})}});
    EXPECT_EQ(twice.at("reply").at("sources").size(), 1u) << twice.dump();
    // "from" and "to" of the reply are the seconds it covers: those asked within those kept, as whole real numbers too
    const json before = session.sendLive({{"command", "get_integrity_record"}, {"from", -1000}, {"to", 3.0}});
    ASSERT_EQ(before.at("status"), "OK") << before.dump();
    EXPECT_EQ(before.at("reply").at("from"), 9 - 119);
    EXPECT_EQ(before.at("reply").at("to"), 3);
    EXPECT_EQ(before.at("reply").at("sources")[0].at("seconds").size(), 3u);
    const json after = session.sendLive({{"command", "get_integrity_record"}, {"from", 7}, {"to", 500}});
    EXPECT_EQ(after.at("reply").at("from"), 7);
    EXPECT_EQ(after.at("reply").at("to"), 9);
    const json later = session.sendLive({{"command", "get_integrity_record"}, {"from", 200}});
    EXPECT_TRUE(later.at("reply").at("from").is_null()) << later.dump();
    EXPECT_TRUE(later.at("reply").at("to").is_null());
    EXPECT_TRUE(later.at("reply").at("sources").empty());
}

// A link that rejects is named from its start to its end
TEST(IntegrityRecordCommand, ALinkThatRejectsIsNamedFromItsStartToItsEnd) {
    SessionDirectory directory;
    Session session(directory, SessionOptions{});
    const json checked = session.sendLive({{"command", "change_network_characteristics"}, {"nodes", json::array()},
                                           {"links", json::array({linkBetween("substation_1", "ARP_1")})},
                                           {"corruption_functions", json::array({{{"type", "bias"}, {"value", 5.0}, {"credibility", "non_credible"}},
                                                                                 {{"type", "integrity_check"}}})}});
    ASSERT_EQ(checked.at("status"), "OK") << checked.dump();
    session.sendMeasurement("substation_1", "S1", 1.25, "substation_1");
    session.run(3);
    EXPECT_TRUE(session.receptions().empty());
    const json reply = session.sendLive({{"command", "get_integrity_record"}});
    ASSERT_EQ(reply.at("reply").at("sources").size(), 1u) << reply.dump();
    EXPECT_EQ(reply.at("reply").at("sources")[0].at("rejected_at"), json::parse(R"({"substation_1 -> ARP_1": 1})"));
}

// The delivery of a marked message is recorded under the lock of the model: a reader on another thread (a command)
// waits for the end of the path
TEST(IntegrityRecordCommand, TheDeliveryIsRecordedUnderTheLockOfTheModel) {
    SessionDirectory directory;
    Session session(directory, SessionOptions{});
    const json falsified = session.sendLive({{"command", "change_network_characteristics"}, {"nodes", json::array()},
                                             {"links", json::array({linkBetween("substation_1", "ARP_1")})},
                                             {"corruption_functions", json::array({{{"type", "bias"}, {"value", 5.0}, {"credibility", "non_credible"}}})}});
    ASSERT_EQ(falsified.at("status"), "OK") << falsified.dump();
    InformationFlowModel& model = session.model();
    std::vector<std::future<json>> readers;
    std::vector<bool> waited;
    model.setMarkedDeliveryObserver([&](const InformationReceived&, uint8_t) {
        readers.push_back(std::async(std::launch::async, [&model] { return model.getIntegrityRecord({}, std::nullopt, std::nullopt, 500); }));
        waited.push_back(readers.back().wait_for(std::chrono::milliseconds(200)) == std::future_status::timeout);
    });
    session.sendMeasurement("substation_1", "S1", 1.25, "substation_1");
    session.run(3);
    ASSERT_EQ(readers.size(), 1u);
    EXPECT_TRUE(waited.at(0));  // the reader could not read while the path was being ended
    const json read = readers.at(0).get();
    ASSERT_EQ(read.at("sources").size(), 1u) << read.dump();
    EXPECT_EQ(read.at("sources")[0].at("seconds"), json::parse("[[1, 0, 0, 1, 0, 0, 0]]"));
    model.setMarkedDeliveryObserver(nullptr);
}

// The reply is bounded in size: the pairs beyond are counted under "omitted"
TEST(IntegrityRecordCommand, TheReplyIsBoundedInSize) {
    // 500 sources, each with 120 seconds of rejections at four elements: about 1.1 MiB without the bound
    IntegrityRecord record;
    for (int i = 0; i < 500; i++) {
        MeasurementReceived m(MeasurementSent("X", Value(1.0), 0.0, "SCADA", {}, "substation_" + std::to_string(i), std::nullopt), 0.0);
        for (int t = 0; t < 120; t++) {
            m.time_sent = t + 0.5;
            for (const char* element : {"ARP_1", "ARP_2", "ARP_3", "ARP_4"}) record.lost(m, message_mark::kNonCredible | message_mark::kLost, element);
        }
    }
    const json unbounded = record.reply(120.0, {}, std::nullopt, std::nullopt, 500, SIZE_MAX);
    ASSERT_EQ(unbounded.at("sources").size(), 500u);
    EXPECT_GT(unbounded.dump().size(), IntegrityRecord::kMaxReplyBytes);
    const json bounded = record.reply(120.0, {}, std::nullopt, std::nullopt, 500);
    EXPECT_LE(bounded.dump().size(), IntegrityRecord::kMaxReplyBytes + 200);
    const size_t returned = bounded.at("sources").size();
    EXPECT_GT(returned, 0u);
    EXPECT_EQ(returned + bounded.at("omitted").get<size_t>(), 500u);
    // At the bound: the first pairs that fit, entry by entry (each written compactly, with its separator)
    size_t two = 0;
    for (size_t i = 0; i < 2; i++) two += unbounded.at("sources")[i].dump().size() + 1;
    EXPECT_EQ(record.reply(120.0, {}, std::nullopt, std::nullopt, 500, two).at("sources").size(), 2u);
    EXPECT_EQ(record.reply(120.0, {}, std::nullopt, std::nullopt, 500, two - 1).at("sources").size(), 1u);
    EXPECT_EQ(record.reply(120.0, {}, std::nullopt, std::nullopt, 500, two - 1).at("omitted"), 499);
    EXPECT_EQ(record.reply(120.0, {}, std::nullopt, std::nullopt, 500, 0).at("omitted"), 500);
    // Through the command, the reply fits the largest NATS message of a server configured by default
    EXPECT_LE(command_reply::textOf({{"status", "OK"}, {"reply", bounded}}, 1024 * 1024).sent.size(), 1024u * 1024u);
}

// The record is written where the model ends the path of a message, under the lock of the model: a non-credible
// message that reaches its destination is counted under "delivered"
TEST(IntegrityRecordCommand, ANonCredibleMessageThatIsDeliveredIsRecorded) {
    SessionDirectory directory;
    Session session(directory, SessionOptions{});
    const json falsified = session.sendLive({{"command", "change_network_characteristics"}, {"nodes", json::array()},
                                             {"links", json::array({linkBetween("substation_1", "ARP_1")})},
                                             {"corruption_functions", json::array({{{"type", "bias"}, {"value", 5.0}, {"credibility", "non_credible"}}})}});
    ASSERT_EQ(falsified.at("status"), "OK") << falsified.dump();
    for (int i = 0; i < 3; i++) session.sendMeasurement("substation_1", "S1_" + std::to_string(i), 1.25 + i, "substation_1");
    session.run(6);
    EXPECT_EQ(session.receptions().size(), 3u);
    const json reply = session.sendLive({{"command", "get_integrity_record"}, {"sources", json::array({"substation_1"})}});
    ASSERT_EQ(reply.at("status"), "OK") << reply.dump();
    ASSERT_EQ(reply.at("reply").at("sources").size(), 1u) << reply.dump();
    EXPECT_EQ(reply.at("reply").at("sources")[0].at("seconds"), json::parse("[[1, 0, 0, 1, 0, 0, 0], [2, 0, 0, 1, 0, 0, 0], [3, 0, 0, 1, 0, 0, 0]]"));
}

namespace {

// A corruption function of the tests: it marks the message non-credible, then fails
class FailingAfterMarking : public CorruptionFunction {
    public:
        void apply(MeasurementReceived&) override { fail(); }
        void apply(ControlReceived&) override { fail(); }

    private:
        static void fail() {
            message_mark::current() |= message_mark::kNonCredible;
            throw std::runtime_error("a function that fails after marking");
        }
};

const ifm::CorruptionFunctionRegistration kFailingAfterMarking(
    "test_failing_after_marking", [](const nlohmann::json&, const ifm::FunctionContext&) { return std::make_shared<FailingAfterMarking>(); }, "tests");

}  // namespace

// A path that fails leaves no mark to the next message
TEST(IntegrityRecordCommand, AMessageAfterAPathThatFailedStartsWithoutAMark) {
    SessionDirectory directory;
    Session session(directory, SessionOptions{});
    const json failing = session.sendLive({{"command", "change_network_characteristics"}, {"nodes", json::array()},
                                           {"links", json::array({linkBetween("substation_1", "ARP_1")})},
                                           {"corruption_functions", json::array({{{"type", "test_failing_after_marking"}}})}});
    ASSERT_EQ(failing.at("status"), "OK") << failing.dump();
    session.run(1);
    InformationFlowModel& model = session.model();
    EXPECT_THROW(model.handleMeasurementSent(MeasurementSent("S1", Value(1.0), 1.0, "SCADA", model.getPath("substation_1", "SCADA"), "substation_1", std::nullopt)),
                 std::runtime_error);
    EXPECT_EQ(message_mark::current(), 0);
    model.handleMeasurementSent(MeasurementSent("S3", Value(1.0), 1.0, "SCADA", model.getPath("substation_3", "SCADA"), "substation_3", std::nullopt));
    session.run(5);
    EXPECT_EQ(session.receptions().size(), 1u);
    const json reply = session.sendLive({{"command", "get_integrity_record"}});
    EXPECT_TRUE(reply.at("reply").at("sources").empty()) << reply.dump();
}

namespace {

// A corruption function of the tests, as a plugin may write one: it marks every command it sees non-credible
class MarkingControls : public CorruptionFunction {
    public:
        void apply(MeasurementReceived&) override {}
        void apply(ControlReceived&) override { message_mark::current() |= message_mark::kNonCredible; }
};

const ifm::CorruptionFunctionRegistration kMarkingControls(
    "test_marking_controls", [](const nlohmann::json&, const ifm::FunctionContext&) { return std::make_shared<MarkingControls>(); }, "tests");

tase2::Tase2Extension tagged(tase2::SignalisationType type) {
    return tase2::Tase2Extension("x", type, tase2::getDefaultCause(type), tase2::QUALITY_VALIDITY_GOOD, false);
}

}  // namespace

// An RTU answers a general interrogation while the interrogation is on its path: each answer is a message of its own,
// sent and carried inside the path of the interrogation, on the same thread. An answer starts without the mark of the
// interrogation, and the interrogation has its own mark again once the answers are on their way.
TEST(IntegrityRecordCommand, TheAnswersToAnInterrogationStartWithoutItsMarkAndItKeepsItsOwn) {
    SessionDirectory directory;
    Session session(directory, SessionOptions{});
    InformationFlowModel& model = session.model();
    std::vector<std::pair<std::string, int>> marked;
    model.setMarkedDeliveryObserver([&](const InformationReceived& info, uint8_t m) { marked.push_back({info.id, m}); });
    // A status of substation_1, which its RTU keeps for the interrogations
    Orchestrator::get().emitLater(MeasurementSent("TS_1", Value(true), 1.0, "SCADA", model.getPath("substation_1", "SCADA"), "substation_1",
                                                  tagged(tase2::SignalisationType::TS)), 1.0);
    session.run(3);
    ASSERT_TRUE(marked.empty());
    // The commands are marked on their way down; a check on the way up verifies what the substation sends
    const json marking = session.sendLive({{"command", "change_network_characteristics"}, {"nodes", json::array()},
                                           {"links", json::array({linkBetween("ARP_1", "substation_1")})},
                                           {"corruption_functions", json::array({{{"type", "test_marking_controls"}}})}});
    ASSERT_EQ(marking.at("status"), "OK") << marking.dump();
    const json check = session.sendLive({{"command", "change_network_characteristics"}, {"nodes", json::array()},
                                         {"links", json::array({linkBetween("substation_1", "ARP_1")})},
                                         {"corruption_functions", json::array({{{"type", "integrity_check"}}})}});
    ASSERT_EQ(check.at("status"), "OK") << check.dump();
    session.run(4);
    const size_t before = session.receptions().size();
    Orchestrator::get().emitLater(ControlSent("CG", Value(0.0), 5.0, "substation_1", model.getPath("SCADA", "substation_1"), "CG",
                                              tagged(tase2::SignalisationType::CG)), 5.0);
    session.run(10);
    model.setMarkedDeliveryObserver(nullptr);
    // The answer, credible, passed the check and reached the SCADA; the interrogation was delivered with its mark
    EXPECT_EQ(session.receptions().size() - before, 1u);
    EXPECT_EQ(model.getLinkState("substation_1", "ARP_1").at("corruption_functions").at(0).at("rejected"), 0);
    ASSERT_EQ(marked.size(), 1u);
    EXPECT_EQ(marked[0].first, "CG");
    EXPECT_EQ(marked[0].second, message_mark::kNonCredible);
    EXPECT_EQ(message_mark::current(), 0);
}

TEST(IntegrityRecordCommand, AWrongRequestIsRefusedWithWhatToWrite) {
    SessionDirectory directory;
    Session session(directory, SessionOptions{});
    auto status = [&session](const json& command) { return session.sendLive(command).at("status").get<std::string>(); };
    const std::string limit = std::to_string(ScenarioHandler::kMaxStateElements);

    EXPECT_EQ(status({{"command", "get_integrity_record"}, {"source", "substation_1"}}),
              "Command 'get_integrity_record': unknown key 'source' (command, sources, from, to)");
    EXPECT_EQ(status({{"command", "get_integrity_record"}, {"t_start", 3}}),
              "Command 'get_integrity_record': unknown key 't_start' (command, sources, from, to); a state is read when the command arrives");
    EXPECT_EQ(status({{"command", "get_integrity_record"}, {"sources", "substation_1"}}),
              "Command 'get_integrity_record': 'sources' must be a list of sources (the topics of the messages), at most " + limit);
    EXPECT_EQ(status({{"command", "get_integrity_record"}, {"sources", json::array({"substation_1", 2})}}),
              "Command 'get_integrity_record', sources[1]: a source is given by its topic");
    EXPECT_EQ(status({{"command", "get_integrity_record"}, {"from", 1.5}}),
              "Command 'get_integrity_record': 'from' must be a whole second (the time of emission of the messages), e.g. 112");
    EXPECT_EQ(status({{"command", "get_integrity_record"}, {"to", "end"}}),
              "Command 'get_integrity_record': 'to' must be a whole second (the time of emission of the messages), e.g. 112");
    EXPECT_EQ(status({{"command", "get_integrity_record"}, {"to", 1e300}}),
              "Command 'get_integrity_record': 'to' must be a whole second (the time of emission of the messages), e.g. 112");
    // A real number that is a whole number is that second
    EXPECT_EQ(status({{"command", "get_integrity_record"}, {"from", 3.0}, {"to", 9.0}}), "OK");
    EXPECT_EQ(status({{"command", "get_integrity_record"}, {"from", 10}, {"to", 9}}),
              "Command 'get_integrity_record': 'from' (10) is after 'to' (9)");
    json sources = json::array();
    for (size_t i = 0; i <= ScenarioHandler::kMaxStateElements; i++) sources.push_back("substation_1");
    EXPECT_EQ(status({{"command", "get_integrity_record"}, {"sources", sources}}),
              "Command 'get_integrity_record': " + std::to_string(ScenarioHandler::kMaxStateElements + 1) + " sources asked, at most " + limit +
                  " in one command: send several commands");
}

TEST(IntegrityRecordCommand, AScenarioFileWithAWrongCheckOrRecordRequestIsRefusedAtTheStart) {
    std::string refusal = refusalAtLoad(fileOf({
        R"({"t_start": 30, "command": "change_network_characteristics", "nodes": ["ARP_1"], "links": [],
            "corruption_functions": [{"type": "integrity_check", "action": "flag", "session_reset": 5}]})"}));
    EXPECT_TRUE(contains(refusal, "is refused for node 'ARP_1': Corruption function 'integrity_check': 'session_reset' goes with \"action\": \"drop\"")) << refusal;
    // A state command reads the model when it arrives: in a file, as the other state commands, it is refused
    refusal = refusalAtLoad(fileOf({R"({"t_start": 30, "command": "get_integrity_record", "from": 1, "to": 9})"}));
    EXPECT_TRUE(contains(refusal, "Command 'get_integrity_record': unknown key 't_start' (command, sources, from, to); a state is read when the command arrives")) << refusal;
    EXPECT_EQ(refusalAtLoad(fileOf({
                  R"({"t_start": 30, "command": "change_network_characteristics", "nodes": ["ARP_1"], "links": [],
                      "corruption_functions": [{"type": "integrity_check", "kinds": ["control"], "session_reset": 5}]})"})),
              "");
}

/*
Copyright (c) 2025-2026, RTE (https://www.rte-france.com)
See AUTHORS.md
SPDX-License-Identifier: MPL-2.0
This file is part of Twin-CR, a platform for real-time cyber-physical
co-simulation of power systems.
*/

// Tests of the network generator, of the combined drop function and of the contingency patterns.
// The registry and the models are linked in, so every generated description is built exactly as the orchestrator does.

#include "ContingencyPatterns.h"
#include "FunctionRegistry.h"
#include "NetworkGenerator.h"
#include "QueueDelayFunction.h"
#include "QueueSteadyState.h"
#include "RelativeTimes.h"

#include <gtest/gtest.h>
#include <ser20/archives/binary.hpp>

#include <algorithm>
#include <cmath>
#include <limits>
#include <map>
#include <memory>
#include <random>
#include <sstream>
#include <tuple>
#include <vector>

using json = nlohmann::json;
using namespace ifm;

namespace {

struct TestInfo : public InformationReceived {
    TestInfo(double t) : InformationReceived("TM_1", Value(1.0), t, "SCADA", {}, "topic", std::nullopt, t) {}
    TestInfo(double arrival, double sent) : InformationReceived("TM_1", Value(1.0), sent, "SCADA", {}, "topic", std::nullopt, arrival) {}
    operator std::string() const override { return "TestInfo"; }
    int constexpr getType() const override { return -1; }
    double getTime() const override { return time_received; }
    void serialize(ClickHouseBinaryBuffer&) const override {}
};

template <class T>
std::string saveToString(const T& object) {
    std::ostringstream os(std::ios::binary);
    {
        ser20::BinaryOutputArchive ar(os);
        ar(object);
    }
    return os.str();
}

template <class T>
T loadFromString(const std::string& data) {
    std::istringstream is(data, std::ios::binary);
    ser20::BinaryInputArchive ar(is);
    T object;
    ar(object);
    return object;
}

std::shared_ptr<DropFunction> makeDrop(const json& config, double now = 0.0, std::shared_ptr<DropFunction> replaced = nullptr, uint64_t seed = 42) {
    return DropFunctionRegistry::get().create(config, FunctionContext{seed, now, std::move(replaced)});
}

std::shared_ptr<QueueDelay> makeQueue(const json& config, uint64_t seed = 1, double now = 0.0) {
    return std::dynamic_pointer_cast<QueueDelay>(DelayFunctionRegistry::get().create(config, FunctionContext{seed, now}));
}

double delayAt(DelayFunction& q, double t, bool* lost = nullptr) {
    TestInfo info(t);
    bool l = q.applyWithLoss(info);
    if (lost) *lost = l;
    return info.time_received - t;
}

/** Two ARPs with three RTUs each under one SCADA: the shape of the 4-bus example, larger. */
json treeGraph(int arps = 2, int rtus_per_arp = 3) {
    json links = json::array();
    for (int a = 1; a <= arps; a++) {
        const std::string arp = "ARP_" + std::to_string(a);
        for (int r = 1; r <= rtus_per_arp; r++)
            links.push_back({{"from", "S" + std::to_string(a) + "_" + std::to_string(r)}, {"fromtype", "RTU"}, {"to", arp}, {"totype", "ARP"}});
        links.push_back({{"from", arp}, {"fromtype", "ARP"}, {"to", "SCADA"}, {"totype", "SCADA"}});
    }
    return {{"links", links}};
}

json withGenerator(json graph, json generator) {
    if (!generator.contains("seed")) generator["seed"] = 20261204;
    graph["generator"] = generator;
    return graph;
}

const json kTypicalHints = {
    {"link_profiles", {{{"fromtype", "RTU"}, {"totype", "ARP"}, {"profile", "wan_iec104"}}, {{"fromtype", "ARP"}, {"totype", "SCADA"}, {"profile", "wan_iccp"}}}},
    {"node_profiles", {{{"type", "RTU"}, {"profile", "rtu_gateway"}}, {{"type", "ARP"}, {"profile", "router"}}, {{"type", "SCADA"}, {"profile", "scada_front_end"}}}}};

const json* entryOf(const json& config, const std::string& from, const std::string& to) {
    for (const auto& c : config.at("links_characteristics"))
        if (c.at("from") == from && c.at("to") == to) return &c;
    return nullptr;
}

const json* entryOf(const json& config, const std::string& node) {
    for (const auto& c : config.at("nodes_characteristics"))
        if (c.at("node") == node) return &c;
    return nullptr;
}

/** Number of messages lost when every loaded element of a generated network receives, at each of 'steps' coupling
 *  steps of one second, the messages of the whole step at the same instant. Sets the number of elements driven. */
int lostWithOneBatchPerStep(const GeneratedNetwork& network, size_t* driven, int steps = 5) {
    std::map<std::string, double> load;
    for (const auto& row : network.report.at("elements")) load[row.at("element").get<std::string>()] = row.at("offered_messages_per_second").get<double>();
    uint64_t seed = 300;
    int lost = 0;
    *driven = 0;
    auto drive = [&](const std::string& name, const json& entry) {
        if (!load.contains(name) || !entry.contains("delay_function")) return;   // the direction away from the sink carries no telemetry
        auto queue = makeQueue(entry.at("delay_function"), ++seed);
        const int batch = static_cast<int>(load.at(name));
        int lost_here = 0;
        for (int step = 0; step < steps; step++) {
            for (int i = 0; i < batch; i++) {
                bool l = false;
                delayAt(*queue, step, &l);
                lost_here += l;
            }
        }
        EXPECT_EQ(lost_here, 0) << name << " loses messages of its own batch: " << entry.at("delay_function").dump();
        lost += lost_here;
        (*driven)++;
    };
    for (const auto& c : network.config.at("links_characteristics")) drive(c.at("from").get<std::string>() + " -> " + c.at("to").get<std::string>(), c);
    for (const auto& c : network.config.at("nodes_characteristics")) drive(c.at("node").get<std::string>(), c);
    return lost;
}

}  // namespace

// ---------------------------------------------------------------------------------------------------------------------
// Generator
// ---------------------------------------------------------------------------------------------------------------------

TEST(Generator, SameSeedSameNetworkAnotherSeedAnotherNetwork) {
    const json input = withGenerator(treeGraph(), kTypicalHints);
    const auto a = generateNetwork(input), b = generateNetwork(input), c = generateNetwork(input, 7);
    EXPECT_EQ(a.config, b.config);
    EXPECT_EQ(a.report, b.report);
    EXPECT_NE(a.config.at("links_characteristics"), c.config.at("links_characteristics"));
    EXPECT_EQ(c.config.at("_generated").at("seed"), 7);
    EXPECT_FALSE(a.config.contains("generator"));
    // Every link in both directions, every node
    EXPECT_EQ(a.config.at("links_characteristics").size(), 16u);
    EXPECT_EQ(a.config.at("nodes_characteristics").size(), 9u);
}

TEST(Generator, DrawsStayInsideTheProfileAndVaryBetweenElements) {
    const auto network = generateNetwork(withGenerator(treeGraph(20, 30), {{"default_link_profile", "wan_iec104"}}));
    const std::vector<double> rates = {64000, 128000, 256000, 512000, 2048000};
    std::map<double, int> rate_count;
    double shortest = 1e9, longest = 0;
    for (const auto& c : network.config.at("links_characteristics")) {
        const auto& q = c.at("delay_function");
        const double rate = q.at("link_rate_bps").get<double>();
        ASSERT_NE(std::find(rates.begin(), rates.end(), rate), rates.end()) << rate;
        rate_count[rate]++;
        const double propagation = q.at("propagation_delay").get<double>();
        ASSERT_GE(propagation, 0.005);
        ASSERT_LE(propagation, 0.05);
        shortest = std::min(shortest, propagation);
        longest = std::max(longest, propagation);
        const auto& loss = c.at("drop_function").at("functions").at(0);
        ASSERT_GE(loss.at("p_loss_good").get<double>(), 1e-7);
        ASSERT_LE(loss.at("p_loss_good").get<double>(), 1e-5);
        ASSERT_EQ(c.at("_profile"), "wan_iec104");
    }
    // The parameters of one element are drawn independently of each other: a long link is not also a lossy one
    double covariance = 0;
    for (const auto& c : network.config.at("links_characteristics")) {
        const double u_delay = (c.at("delay_function").at("propagation_delay").get<double>() - 0.005) / 0.045;
        const double u_loss = std::log(c.at("drop_function").at("functions").at(0).at("p_loss_good").get<double>() / 1e-7) / std::log(100.0);
        covariance += (u_delay - 0.5) * (u_loss - 0.5) / 1240.0;
    }
    EXPECT_LT(std::fabs(covariance) * 12.0, 0.15);         // correlation of two uniform draws, 1 if they were the same draw
    EXPECT_EQ(rate_count.size(), rates.size());            // 620 links: every standard rate is drawn
    for (const auto& [rate, count] : rate_count) EXPECT_GT(count, 2 * 620 / 5 / 2) << rate;  // and none is rare
    EXPECT_LT(shortest, 0.007);
    EXPECT_GT(longest, 0.035);
}

TEST(Generator, BothDirectionsOfALinkGetTheSameParameters) {
    const auto network = generateNetwork(withGenerator(treeGraph(), kTypicalHints));
    const json* up = entryOf(network.config, "S1_1", "ARP_1");
    const json* down = entryOf(network.config, "ARP_1", "S1_1");
    ASSERT_TRUE(up && down);
    EXPECT_EQ(up->at("delay_function"), down->at("delay_function"));
    EXPECT_EQ(up->at("drop_function"), down->at("drop_function"));
    EXPECT_NE(up->at("delay_function"), entryOf(network.config, "S1_2", "ARP_1")->at("delay_function"));
}

TEST(Generator, AddingAnElementDoesNotChangeTheOthers) {
    const auto small = generateNetwork(withGenerator(treeGraph(2, 3), kTypicalHints));
    const auto large = generateNetwork(withGenerator(treeGraph(3, 5), kTypicalHints));
    for (const auto& c : small.config.at("links_characteristics")) {
        const json* same = entryOf(large.config, c.at("from"), c.at("to"));
        ASSERT_TRUE(same);
        EXPECT_EQ(c, *same);
    }
    for (const auto& c : small.config.at("nodes_characteristics")) EXPECT_EQ(c, *entryOf(large.config, c.at("node")));
}

TEST(Generator, HintsAreFollowedMostSpecificFirstAndGivenCharacteristicsAreKept) {
    json graph = treeGraph();
    graph["links"][0]["link_type"] = "satellite_vsat";   // S1_1 - ARP_1: preferred hint spelling on the link itself
    graph["links_characteristics"] = {{{"from", "S2_1"}, {"to", "ARP_2"}, {"delay_function", {{"type", "fixed"}, {"delay", 0.25}}}}};
    graph["nodes_characteristics"] = {{{"node", "ARP_2"}, {"drop_function", {{"type", "random"}, {"value", 0.5}}}}};
    const json generator = {
        {"link_profiles", {{{"fromtype", "SCADA"}, {"totype", "ARP"}, {"profile", "wan_iccp"}},           // broad rule deliberately first
                           {{"from", "SCADA"}, {"to", "ARP_1"}, {"profile", "cellular_lte"}}}},           // name rule is more specific regardless of order
        {"node_profiles", {{{"type", "ARP"}, {"profile", "router"}}, {{"node", "ARP_1"}, {"profile", "ethernet_switch"}}}},
        {"default_link_profile", "serial_iec101"}};
    const auto network = generateNetwork(withGenerator(graph, generator));
    EXPECT_EQ(entryOf(network.config, "S1_1", "ARP_1")->at("_profile"), "satellite_vsat");
    EXPECT_EQ(entryOf(network.config, "ARP_1", "S1_1")->at("_profile"), "satellite_vsat");
    EXPECT_EQ(entryOf(network.config, "ARP_1", "SCADA")->at("_profile"), "cellular_lte");
    EXPECT_EQ(entryOf(network.config, "ARP_2", "SCADA")->at("_profile"), "wan_iccp");
    EXPECT_EQ(entryOf(network.config, "S1_2", "ARP_1")->at("_profile"), "serial_iec101");
    EXPECT_EQ(entryOf(network.config, "ARP_1")->at("_profile"), "ethernet_switch");   // the node rule wins over the type rule
    // Given characteristics are neither replaced nor duplicated; the other direction of that link is generated
    EXPECT_EQ(entryOf(network.config, "S2_1", "ARP_2")->at("delay_function").at("type"), "fixed");
    EXPECT_FALSE(entryOf(network.config, "S2_1", "ARP_2")->contains("_profile"));
    EXPECT_EQ(entryOf(network.config, "ARP_2", "S2_1")->at("_profile"), "serial_iec101");
    EXPECT_EQ(entryOf(network.config, "ARP_2")->at("drop_function").at("type"), "random");
    EXPECT_EQ(entryOf(network.config, "S1_1"), nullptr);   // no profile for RTU nodes: left alone
    for (const auto& link : network.config.at("links")) {
        EXPECT_FALSE(link.contains("profile"));
        EXPECT_FALSE(link.contains("link_type"));
    }

    graph = treeGraph();
    graph["links"][0]["profile"] = "wan_iec104";  // backward-compatible alias
    graph["links"][0]["link_type"] = "station_bus";
    EXPECT_THROW(generateNetwork(withGenerator(graph, generator)), std::invalid_argument);
}

TEST(Generator, ProfilesCanBeAddedOrExtended) {
    const json generator = {
        {"default_link_profile", "microwave"},
        {"profiles", {
            {"a_microwave_child", {{"extends", "microwave"}}},  // sorts before its custom parent: order must not matter
            {"microwave", {
                {"extends", "radio_narrowband"},
                {"delay_function", {{"link_rate_bps", 3.4e7}, {"propagation_delay", 0.001}}}
            }}
        }}
    };
    const auto network = generateNetwork(withGenerator(treeGraph(), generator));
    const auto& q = entryOf(network.config, "S1_1", "ARP_1")->at("delay_function");
    EXPECT_EQ(q.at("link_rate_bps"), 3.4e7);
    EXPECT_EQ(q.at("propagation_delay"), 0.001);
    EXPECT_EQ(q.at("message_size_bytes"), 30);   // kept from the extended profile
    json child_generator = generator;
    child_generator["default_link_profile"] = "a_microwave_child";
    EXPECT_EQ(generateNetwork(withGenerator(treeGraph(), child_generator)).config.at("links_characteristics").at(0).at("delay_function"), q);
    EXPECT_THROW(generateNetwork(withGenerator(treeGraph(), {{"default_link_profile", "fibre"}})), std::invalid_argument);
    EXPECT_THROW(generateNetwork(withGenerator(treeGraph(), {{"defaut_link_profile", "wan_iccp"}})), std::invalid_argument);   // typo
    EXPECT_THROW(generateNetwork(treeGraph()), std::invalid_argument);   // no generator
    EXPECT_THROW(generateNetwork(withGenerator(treeGraph(), {{"default_link_profile", "a"}, {"profiles", {{"a", {{"extends", "b"}}}, {"b", {{"extends", "a"}}}}}})),
                 std::invalid_argument);
}

TEST(Generator, EveryBuiltInProfileGivesFunctionsThatTheRegistryAccepts) {
    const json profiles = builtinProfiles();
    for (const auto& [name, profile] : profiles.items()) {
        EXPECT_TRUE(profile.contains("description") && profile.contains("basis")) << name;
        for (uint64_t seed = 1; seed <= 20; seed++) {
            const auto network = generateNetwork(withGenerator(treeGraph(1, 1), {{"default_link_profile", name}, {"default_node_profile", name}}), seed);
            for (const char* list : {"links_characteristics", "nodes_characteristics"}) {
                for (const auto& c : network.config.at(list)) {
                    ASSERT_TRUE(c.contains("delay_function")) << name;
                    ASSERT_NO_THROW(DelayFunctionRegistry::get().create(c.at("delay_function"), FunctionContext{seed, 0.0})) << name << " " << c.dump();
                    if (c.contains("drop_function")) {
                        ASSERT_NO_THROW(makeDrop(c.at("drop_function"))) << name << " " << c.dump();
                    }
                }
            }
        }
    }
}

TEST(Generator, CapacityFollowsTheOfferedLoad) {
    json generator = kTypicalHints;
    generator["traffic"] = {{"messages_per_second", {{"RTU", 200}}}, {"max_utilisation", 0.6}, {"coupling_step", 1.0}};
    const auto network = generateNetwork(withGenerator(treeGraph(4, 25), generator));
    std::map<std::string, json> rows;
    for (const auto& row : network.report.at("elements")) rows[row.at("element").get<std::string>()] = row;
    // Loads add up along the tree: 200 per RTU, 25 RTUs per ARP, 4 ARPs
    EXPECT_DOUBLE_EQ(rows.at("S1_1").at("offered_messages_per_second"), 200.0);
    EXPECT_DOUBLE_EQ(rows.at("S1_1 -> ARP_1").at("offered_messages_per_second"), 200.0);
    EXPECT_DOUBLE_EQ(rows.at("ARP_1").at("offered_messages_per_second"), 5000.0);
    EXPECT_DOUBLE_EQ(rows.at("ARP_1 -> SCADA").at("offered_messages_per_second"), 5000.0);
    EXPECT_DOUBLE_EQ(rows.at("SCADA").at("offered_messages_per_second"), 20000.0);
    EXPECT_FALSE(rows.contains("ARP_1 -> S1_1"));   // nothing flows away from the sink
    for (const auto& [name, row] : rows) {
        ASSERT_LE(row.at("utilisation").get<double>(), 0.6 + 1e-9) << name;
        ASSERT_TRUE(row.contains("mean_seconds")) << name;
    }
    EXPECT_TRUE(network.report.at("summary").at("unstable_elements").empty());
    EXPECT_GT(network.report.at("adjusted_for_load").size(), 20u);   // 64 kbit/s cannot carry 200 messages of 80 bytes per second
    // An adjusted element is exactly at the target, with the capacity written in the configuration
    for (const auto& change : network.report.at("adjusted_for_load")) {
        if (!change.contains("link_rate_bps")) continue;
        EXPECT_GT(change.at("link_rate_bps").at("used").get<double>(), change.at("link_rate_bps").at("drawn").get<double>());
        const std::string element = change.at("element");
        EXPECT_GT(rows.at(element).at("utilisation").get<double>(), 0.55) << element;
    }
    // The other direction keeps the drawn rate (it carries the commands, not the telemetry)
    const auto& sized = *entryOf(network.config, "ARP_1", "SCADA");
    EXPECT_GE(sized.at("delay_function").at("link_rate_bps").get<double>(), 5000 * 300 * 8 / 0.6);
    EXPECT_GT(network.report.at("summary").at("slowest_path_one_step_of_batches_seconds").get<double>(), network.report.at("summary").at("slowest_path_mean_seconds").get<double>());
}

TEST(Generator, AnalysisAgreesWithTheClosedFormWait) {
    // The mean time in an element reported by the generator is the service plus the closed-form wait of the queue
    for (int servers : {1, 2, 4}) {
        for (double scv : {0.0, 1.0}) {
            for (double utilisation : {0.1, 0.5, 0.9}) {
                generator::Service s;
                s.known = true;
                s.mean = 0.004;
                s.scv = scv;
                s.servers = servers;
                const double rate = utilisation * servers / s.mean;
                auto wait = ifm::steady::waitOf(s.mean, scv, servers, rate);
                ASSERT_TRUE(wait);
                const double reported = generator::meanSojourn(s, rate);
                EXPECT_NEAR(s.mean + wait->mean, reported, 1e-12 * reported) << servers << " servers, scv " << scv << ", load " << utilisation;
            }
        }
    }
}

TEST(Generator, BuffersHoldTheBatchOfOneCouplingStep) {
    // The IFM emits the messages of a coupling step at one instant: an element loaded to 60 % of its capacity receives
    // 0.6 s of work at once every second, more than a buffer drawn for a steady stream may hold
    json generator = kTypicalHints;
    generator["traffic"] = {{"messages_per_second", {{"RTU", 200}}}, {"max_utilisation", 0.6}, {"coupling_step", 1.0}};
    const auto network = generateNetwork(withGenerator(treeGraph(4, 25), generator));
    size_t driven = 0;
    EXPECT_EQ(lostWithOneBatchPerStep(network, &driven), 0);
    EXPECT_EQ(driven, 100u + 100u + 4u + 4u + 1u);   // RTU nodes and links, ARP nodes and links, the SCADA node
    // A raised buffer is reported with the value that was drawn
    size_t raised = 0;
    for (const auto& change : network.report.at("adjusted_for_load")) {
        if (!change.contains("max_backlog_seconds")) continue;
        EXPECT_GT(change.at("max_backlog_seconds").at("used").get<double>(), change.at("max_backlog_seconds").at("drawn").get<double>());
        raised++;
    }
    EXPECT_GT(raised, 4u);   // at least the ARP nodes and the ARP links, whose profiles draw buffers below 0.6 s
}

TEST(Generator, BuffersInMessagesAndBytesHoldTheBatchToo) {
    const json link = {{"delay_function", {{"type", "queue"}, {"link_rate_bps", 64000}, {"message_size_bytes", 80}, {"max_queue_bytes", 800}}}};
    const json node = {{"delay_function", {{"type", "queue"}, {"service_time", {{"type", "fixed"}, {"value", 0.001}}}, {"max_queue_messages", 5}}}};
    json generator = {{"default_link_profile", "small_link"}, {"default_node_profile", "small_node"},
                      {"profiles", {{"small_link", link}, {"small_node", node}}},
                      {"traffic", {{"messages_per_second", {{"RTU", 50}}}, {"max_utilisation", 0.7}, {"coupling_step", 1.0}}}};
    const auto network = generateNetwork(withGenerator(treeGraph(2, 3), generator));
    size_t driven = 0;
    EXPECT_EQ(lostWithOneBatchPerStep(network, &driven), 0);
    EXPECT_EQ(driven, 6u + 6u + 2u + 2u + 1u);
    EXPECT_GE(entryOf(network.config, "S1_1")->at("delay_function").at("max_queue_messages").get<int>(), 50);
    EXPECT_GE(entryOf(network.config, "S1_1", "ARP_1")->at("delay_function").at("max_queue_bytes").get<double>(), 50 * 80);
    // The direction that carries no declared traffic keeps what the profile gave
    EXPECT_EQ(entryOf(network.config, "ARP_1", "S1_1")->at("delay_function").at("max_queue_bytes").get<double>(), 800);

    // Without a coupling step the sources are taken as steady streams and the buffers are left as drawn
    generator["traffic"].erase("coupling_step");
    const auto steady = generateNetwork(withGenerator(treeGraph(2, 3), generator));
    EXPECT_EQ(entryOf(steady.config, "S1_1")->at("delay_function").at("max_queue_messages").get<int>(), 5);
    EXPECT_EQ(entryOf(steady.config, "S1_1", "ARP_1")->at("delay_function").at("max_queue_bytes").get<double>(), 800);
}

TEST(Generator, ReportMatchesTheSimulatedJacksonNetwork) {
    // Exponential services everywhere and Poisson sources: an open Jackson network on a tree, for which the mean time
    // in each element is exact (product form). The generated functions are driven in arrival order at each element.
    const json exponential_link = {{"delay_function", {{"type", "queue"}, {"service_time", {{"type", "exponential"}, {"mean", {{"draw", "log_uniform"}, {"min", 0.002}, {"max", 0.006}}}}},
                                                       {"propagation_delay", {{"draw", "uniform"}, {"min", 0.001}, {"max", 0.01}}}}}};
    const json exponential_node = {{"delay_function", {{"type", "queue"}, {"service_time", {{"type", "exponential"}, {"mean", {{"draw", "log_uniform"}, {"min", 0.0005}, {"max", 0.002}}}}}}}};
    const json generator = {{"default_link_profile", "jackson_link"}, {"default_node_profile", "jackson_node"},
                            {"profiles", {{"jackson_link", exponential_link}, {"jackson_node", exponential_node}}},
                            {"traffic", {{"messages_per_second", {{"RTU", 40}}}, {"max_utilisation", 0.75}}}};
    const auto network = generateNetwork(withGenerator(treeGraph(2, 3), generator), 5);

    std::map<std::string, std::shared_ptr<DelayFunction>> functions;   // "A>B" or "@N"
    uint64_t seed = 100;
    for (const auto& c : network.config.at("links_characteristics"))
        functions[c.at("from").get<std::string>() + ">" + c.at("to").get<std::string>()] = makeQueue(c.at("delay_function"), ++seed);
    for (const auto& c : network.config.at("nodes_characteristics")) functions["@" + c.at("node").get<std::string>()] = makeQueue(c.at("delay_function"), ++seed);

    struct Message { int source; double sent, at; };
    const std::vector<std::pair<std::string, std::string>> sources = {{"S1_1", "ARP_1"}, {"S1_2", "ARP_1"}, {"S1_3", "ARP_1"}, {"S2_1", "ARP_2"}, {"S2_2", "ARP_2"}, {"S2_3", "ARP_2"}};
    std::vector<Message> messages;
    Rng rng(9);
    std::exponential_distribution<double> gap(40.0);
    for (int s = 0; s < 6; s++) {
        double t = 0;
        for (int i = 0; i < 60000; i++) {
            t += gap(rng);
            messages.push_back({s, t, t});
        }
    }
    auto cross = [&](const std::string& element, auto&& belongs) {
        std::vector<Message*> batch;
        for (auto& m : messages) if (belongs(m)) batch.push_back(&m);
        std::sort(batch.begin(), batch.end(), [](const Message* a, const Message* b) { return a->at < b->at; });
        for (Message* m : batch) {
            TestInfo info(m->at, m->at);
            ASSERT_FALSE(functions.at(element)->applyWithLoss(info));
            m->at = info.time_received;
        }
    };
    for (int s = 0; s < 6; s++) {
        cross("@" + sources[s].first, [s](const Message& m) { return m.source == s; });
        cross(sources[s].first + ">" + sources[s].second, [s](const Message& m) { return m.source == s; });
    }
    for (int a = 0; a < 2; a++) {
        const std::string arp = "ARP_" + std::to_string(a + 1);
        cross("@" + arp, [a](const Message& m) { return m.source / 3 == a; });
        cross(arp + ">SCADA", [a](const Message& m) { return m.source / 3 == a; });
    }
    cross("@SCADA", [](const Message&) { return true; });

    std::vector<double> sum(6, 0.0);
    std::vector<int> count(6, 0);
    for (const auto& m : messages) {
        if (m.sent < 100.0) continue;   // warm-up
        sum[static_cast<size_t>(m.source)] += m.at - m.sent;
        count[static_cast<size_t>(m.source)]++;
    }
    for (const auto& path : network.report.at("paths")) {
        const std::string source = path.at("source");
        const auto s = static_cast<size_t>(std::find_if(sources.begin(), sources.end(), [&source](const auto& p) { return p.first == source; }) - sources.begin());
        const double simulated = sum[s] / count[s], predicted = path.at("mean_seconds").get<double>();
        EXPECT_NEAR(simulated, predicted, 0.04 * predicted) << source << " simulated " << simulated << " predicted " << predicted;
    }
    EXPECT_GT(network.report.at("summary").at("highest_utilisation").get<double>(), 0.4);   // the queues do wait
}

namespace {

const json kJacksonLink = {{"delay_function", {{"type", "queue"}, {"service_time", {{"type", "exponential"}, {"mean", {{"draw", "log_uniform"}, {"min", 0.002}, {"max", 0.006}}}}},
                                               {"propagation_delay", {{"draw", "uniform"}, {"min", 0.001}, {"max", 0.01}}}}}};
const json kJacksonNode = {{"delay_function", {{"type", "queue"}, {"service_time", {{"type", "exponential"}, {"mean", {{"draw", "log_uniform"}, {"min", 0.0005}, {"max", 0.002}}}}}}}};

json jacksonGenerator(bool steady_state) {
    json traffic = {{"messages_per_second", {{"RTU", 40}}}, {"max_utilisation", 0.7}, {"coupling_step", 1.0}};
    if (steady_state) traffic["steady_state"] = true;
    return {{"default_link_profile", "jackson_link"}, {"default_node_profile", "jackson_node"},
            {"profiles", {{"jackson_link", kJacksonLink}, {"jackson_node", kJacksonNode}}}, {"traffic", traffic}};
}

}  // namespace

TEST(Generator, SteadyStateWritesTheLoadOnAnalysableElements) {
    const auto network = generateNetwork(withGenerator(treeGraph(2, 3), jacksonGenerator(true)));
    std::map<std::string, double> load;
    for (const auto& row : network.report.at("elements")) load[row.at("element").get<std::string>()] = row.at("offered_messages_per_second").get<double>();
    size_t written = 0;
    for (const auto& c : network.config.at("links_characteristics")) {
        const std::string name = c.at("from").get<std::string>() + " -> " + c.at("to").get<std::string>();
        const json& queue = c.at("delay_function");
        if (!load.contains(name)) {  // the direction away from the sink carries no declared traffic
            EXPECT_FALSE(queue.contains("offered_messages_per_second")) << name;
            EXPECT_FALSE(queue.contains("coupling_step")) << name;
            continue;
        }
        EXPECT_EQ(queue.at("offered_messages_per_second").get<double>(), load.at(name)) << name;
        EXPECT_EQ(queue.at("coupling_step").get<double>(), 1.0) << name;
        EXPECT_EQ(makeQueue(queue)->state(0.0).at("mode"), "steady_state") << name;
        written++;
    }
    for (const auto& c : network.config.at("nodes_characteristics")) {
        const std::string name = c.at("node");
        EXPECT_EQ(c.at("delay_function").at("offered_messages_per_second").get<double>(), load.at(name)) << name;
        EXPECT_EQ(makeQueue(c.at("delay_function"))->state(0.0).at("mode"), "steady_state") << name;
        written++;
    }
    EXPECT_EQ(written, 6u + 6u + 2u + 2u + 1u);
    EXPECT_EQ(network.report.at("summary").at("steady_state_elements"), 17);
    EXPECT_EQ(network.report.at("summary").at("simulated_elements"), 0);
    EXPECT_TRUE(network.report.at("left_as_given").empty());
}

TEST(Generator, SteadyStateLeavesOtherServicesSimulated) {
    json generator = jacksonGenerator(true);
    // a service that is not exponential on the nodes, sizes per class of message on the links
    generator["profiles"]["jackson_node"] = {{"delay_function", {{"type", "queue"}, {"service_time", {{"type", "gamma"}, {"mean", 0.001}, {"stddev", 0.0005}}}}}};
    generator["profiles"]["jackson_link"] = {{"delay_function", {{"type", "queue"}, {"link_rate_bps", 256000}, {"message_size_bytes", 60}, {"message_sizes_bytes", {{"TS", 30}}}}}};
    const auto network = generateNetwork(withGenerator(treeGraph(2, 3), generator));
    for (const json* entry : {entryOf(network.config, "S1_1"), entryOf(network.config, "S1_1", "ARP_1"), entryOf(network.config, "SCADA")}) {
        const json& queue = entry->at("delay_function");
        EXPECT_EQ(queue.at("coupling_step").get<double>(), 1.0);
        EXPECT_FALSE(queue.contains("offered_messages_per_second"));
        EXPECT_EQ(makeQueue(queue)->state(0.0).at("mode"), "simulated");
    }
    EXPECT_EQ(network.report.at("summary").at("steady_state_elements"), 0);
    EXPECT_EQ(network.report.at("summary").at("simulated_elements"), 17);
}

namespace {

/** Every loaded generated queue is in steady state exactly when the generator wrote its load, and the report counts them. */
void expectTheCountsOfTheReportToBeThoseOfTheQueues(const GeneratedNetwork& network) {
    std::map<std::string, double> load;
    for (const auto& row : network.report.at("elements")) load[row.at("element").get<std::string>()] = row.at("offered_messages_per_second").get<double>();
    size_t steady = 0, simulated = 0;
    auto check = [&](const std::string& name, const json& entry) {
        if (!load.contains(name) || !entry.contains("_profile")) return;  // no declared traffic, or given in the input
        // The queue of the element, and the queue of its backup: each counts
        for (const json* functions : {&entry, entry.contains("backup") ? &entry.at("backup") : nullptr}) {
            if (!functions) continue;
            const json& queue = functions->at("delay_function");
            const bool in_steady_state = makeQueue(queue)->state(0.0).at("mode") == "steady_state";
            EXPECT_EQ(queue.contains("offered_messages_per_second"), in_steady_state) << name << " " << queue.dump();
            (in_steady_state ? steady : simulated)++;
        }
    };
    for (const auto& c : network.config.at("links_characteristics")) check(c.at("from").get<std::string>() + " -> " + c.at("to").get<std::string>(), c);
    for (const auto& c : network.config.at("nodes_characteristics")) check(c.at("node").get<std::string>(), c);
    EXPECT_EQ(network.report.at("summary").at("steady_state_elements"), steady);
    EXPECT_EQ(network.report.at("summary").at("simulated_elements"), simulated);
}

}  // namespace

TEST(Generator, SteadyStateCountsAreThoseOfTheQueues) {
    expectTheCountsOfTheReportToBeThoseOfTheQueues(generateNetwork(withGenerator(treeGraph(2, 3), jacksonGenerator(true))));
    json typical = kTypicalHints;
    typical["traffic"] = {{"messages_per_second", {{"RTU", 20}}}, {"coupling_step", 1.0}, {"steady_state", true}};
    expectTheCountsOfTheReportToBeThoseOfTheQueues(generateNetwork(withGenerator(treeGraph(2, 3), typical)));
    // The queue of a backup counts as one more
    typical["link_profiles"][0]["backup_type"] = "radio_narrowband";
    typical["link_profiles"][0]["backup_switchover"] = 5;
    expectTheCountsOfTheReportToBeThoseOfTheQueues(generateNetwork(withGenerator(treeGraph(2, 3), typical)));
}

TEST(Generator, AShiftThatVariesInTimeIsNotInSteadyState) {
    // The shift of an exponential service written as a time function: the queue has no closed form for it
    json generator = jacksonGenerator(true);
    generator["profiles"]["jackson_node"]["delay_function"]["service_time"]["shift"] = {{"type", "ramp"}, {"start", 10}, {"end", 20}, {"from", 0.0}, {"to", 0.0005}};
    const auto network = generateNetwork(withGenerator(treeGraph(2, 3), generator));
    const json& queue = entryOf(network.config, "SCADA")->at("delay_function");
    EXPECT_FALSE(queue.contains("offered_messages_per_second"));
    EXPECT_EQ(makeQueue(queue)->state(0.0).at("mode"), "simulated");
    EXPECT_EQ(network.report.at("summary").at("steady_state_elements"), 8);   // the links
    EXPECT_EQ(network.report.at("summary").at("simulated_elements"), 9);      // the nodes
    expectTheCountsOfTheReportToBeThoseOfTheQueues(network);
    // such a service is not analysed either: its mean is not that of the constants written
    EXPECT_EQ(network.report.at("summary").at("unanalysable_elements").size(), 9u);
    // a shift of zero written as a number is no shift
    generator["profiles"]["jackson_node"]["delay_function"]["service_time"]["shift"] = 0.0;
    const auto none = generateNetwork(withGenerator(treeGraph(2, 3), generator));
    EXPECT_EQ(none.report.at("summary").at("steady_state_elements"), 17);
    expectTheCountsOfTheReportToBeThoseOfTheQueues(none);
    // and a shift that is not zero leaves the element simulated, with its mean in the report
    generator["profiles"]["jackson_node"]["delay_function"]["service_time"]["shift"] = 0.0001;
    const auto shifted = generateNetwork(withGenerator(treeGraph(2, 3), generator));
    EXPECT_EQ(shifted.report.at("summary").at("steady_state_elements"), 8);
    EXPECT_TRUE(shifted.report.at("summary").at("unanalysable_elements").empty());
    expectTheCountsOfTheReportToBeThoseOfTheQueues(shifted);
}

TEST(Generator, TheMessageSizeOfTheTrafficIsWrittenOnLinksThatGiveNone) {
    // A link profile without a message size, sized by the generator for the 30-byte messages of the traffic: the queue
    // has to serve messages of that size, not of its own default, or it would not carry the load it was sized for
    json generator = jacksonGenerator(true);
    generator["profiles"]["jackson_link"] = {{"delay_function", {{"type", "queue"}, {"link_rate_bps", 1000}}}};
    generator["traffic"]["message_size_bytes"] = 30;
    const auto network = generateNetwork(withGenerator(treeGraph(2, 3), generator));
    const json& queue = entryOf(network.config, "ARP_1", "SCADA")->at("delay_function");
    EXPECT_EQ(queue.at("message_size_bytes"), 30);
    EXPECT_EQ(makeQueue(queue)->state(0.0).at("mode"), "steady_state");
    EXPECT_FALSE(entryOf(network.config, "SCADA", "ARP_1")->at("delay_function").contains("message_size_bytes"));  // no declared traffic
    EXPECT_EQ(network.report.at("summary").at("steady_state_elements"), 17);
    expectTheCountsOfTheReportToBeThoseOfTheQueues(network);
    // the delay of the element in a run is the one of the report
    for (const auto& row : network.report.at("elements")) {
        if (row.at("element") != "ARP_1 -> SCADA") continue;
        auto q = makeQueue(queue, 77);
        double sum = 0;
        for (int step = 0; step < 2000; step++)
            for (int i = 0; i < 120; i++) sum += delayAt(*q, step);
        EXPECT_NEAR(sum / (2000 * 120), row.at("mean_seconds").get<double>(), 0.03 * row.at("mean_seconds").get<double>());
    }
    // a profile that gives its size keeps it, and without a size in the traffic nothing is written
    generator["profiles"]["jackson_link"]["delay_function"]["message_size_bytes"] = 80;
    EXPECT_EQ(entryOf(generateNetwork(withGenerator(treeGraph(2, 3), generator)).config, "ARP_1", "SCADA")->at("delay_function").at("message_size_bytes"), 80);
    generator["profiles"]["jackson_link"]["delay_function"].erase("message_size_bytes");
    generator["traffic"].erase("message_size_bytes");
    EXPECT_FALSE(entryOf(generateNetwork(withGenerator(treeGraph(2, 3), generator)).config, "ARP_1", "SCADA")->at("delay_function").contains("message_size_bytes"));
}

TEST(Generator, SteadyStateNeedsACouplingStep) {
    json generator = jacksonGenerator(true);
    generator["traffic"].erase("coupling_step");
    EXPECT_THROW(generateNetwork(withGenerator(treeGraph(2, 3), generator)), std::invalid_argument);
}

TEST(Generator, SteadyStateOffChangesNothing) {
    json off = jacksonGenerator(false);
    const auto absent = generateNetwork(withGenerator(treeGraph(2, 3), off));
    off["traffic"]["steady_state"] = false;
    auto explicit_off = generateNetwork(withGenerator(treeGraph(2, 3), off));
    EXPECT_EQ(absent.report, explicit_off.report);
    explicit_off.config["_generated"]["generator"]["traffic"].erase("steady_state");  // the input is recorded as given
    EXPECT_EQ(absent.config, explicit_off.config);
    EXPECT_FALSE(absent.report.contains("left_as_given"));
    EXPECT_FALSE(absent.report.at("summary").contains("steady_state_elements"));
    EXPECT_FALSE(entryOf(absent.config, "SCADA")->at("delay_function").contains("coupling_step"));
}

TEST(Generator, GivenElementsAreListed) {
    json graph = treeGraph(2, 3);
    const json given = {{"type", "queue"}, {"link_rate_bps", 1000000}, {"message_size_bytes", 60}};
    graph["links_characteristics"] = json::array({{{"from", "ARP_1"}, {"to", "SCADA"}, {"delay_function", given}}});
    const auto network = generateNetwork(withGenerator(graph, jacksonGenerator(true)));
    EXPECT_EQ(entryOf(network.config, "ARP_1", "SCADA")->at("delay_function"), given);
    EXPECT_EQ(network.report.at("left_as_given"), json::array({"ARP_1 -> SCADA"}));
    EXPECT_EQ(network.report.at("summary").at("steady_state_elements"), 16);
}

TEST(Generator, ARunInSteadyStateReproducesTheReport) {
    // Every element receives the messages of a step at one instant, as in a run, and still shows the mean of the report
    const auto network = generateNetwork(withGenerator(treeGraph(2, 3), jacksonGenerator(true)), 5);
    std::map<std::string, std::shared_ptr<DelayFunction>> functions;   // "A>B" or "@N"
    uint64_t seed = 500;
    for (const auto& c : network.config.at("links_characteristics"))
        functions[c.at("from").get<std::string>() + ">" + c.at("to").get<std::string>()] = makeQueue(c.at("delay_function"), ++seed);
    for (const auto& c : network.config.at("nodes_characteristics")) functions["@" + c.at("node").get<std::string>()] = makeQueue(c.at("delay_function"), ++seed);
    const std::vector<std::pair<std::string, std::string>> sources = {{"S1_1", "ARP_1"}, {"S1_2", "ARP_1"}, {"S1_3", "ARP_1"}, {"S2_1", "ARP_2"}, {"S2_2", "ARP_2"}, {"S2_3", "ARP_2"}};
    std::vector<double> sum(6, 0.0);
    const int steps = 600, per_step = 40;
    for (int step = 0; step < steps; step++) {
        for (size_t s = 0; s < 6; s++) {
            for (int i = 0; i < per_step; i++) {
                TestInfo info(static_cast<double>(step));
                for (const std::string& element : {"@" + sources[s].first, sources[s].first + ">" + sources[s].second, "@" + sources[s].second,
                                                   sources[s].second + ">SCADA", std::string("@SCADA")})
                    ASSERT_FALSE(functions.at(element)->applyWithLoss(info)) << element;
                sum[s] += info.time_received - step;
            }
        }
    }
    for (const auto& path : network.report.at("paths")) {
        const std::string source = path.at("source");
        const auto s = static_cast<size_t>(std::find_if(sources.begin(), sources.end(), [&source](const auto& p) { return p.first == source; }) - sources.begin());
        const double simulated = sum[s] / (steps * per_step), predicted = path.at("mean_seconds").get<double>();
        EXPECT_NEAR(simulated, predicted, 0.02 * predicted) << source << " simulated " << simulated << " predicted " << predicted;
    }
}

// A backup path named by a link rule or a link hint: drawn from its own profile, sized for the traffic of the link,
// written on both directions, reported when it carries the traffic of the link
json backupGenerator() {
    json generator = kTypicalHints;
    generator["link_profiles"][0]["backup_type"] = "radio_narrowband";
    generator["link_profiles"][0]["backup_switchover"] = 2.5;
    generator["traffic"] = {{"messages_per_second", {{"RTU", 200}}}, {"max_utilisation", 0.6}, {"coupling_step", 1.0}};
    return generator;
}

TEST(Generator, ALinkRuleGivesABackupSizedForTheTrafficOfTheLink) {
    const auto network = generateNetwork(withGenerator(treeGraph(2, 3), backupGenerator()));
    for (const auto& [a, b] : {std::pair{"S1_1", "ARP_1"}, std::pair{"ARP_1", "S1_1"}}) {
        const json& entry = *entryOf(network.config, a, b);
        ASSERT_TRUE(entry.contains("backup")) << a << " -> " << b;
        EXPECT_EQ(entry.at("backup").at("switchover"), 2.5);
        EXPECT_EQ(entry.at("backup").at("delay_function").at("type"), "queue");
        EXPECT_TRUE(entry.at("backup").contains("drop_function"));
        // Functions the registries accept
        EXPECT_NE(makeQueue(entry.at("backup").at("delay_function")), nullptr);
        EXPECT_NE(makeDrop(entry.at("backup").at("drop_function")), nullptr);
    }
    EXPECT_FALSE(entryOf(network.config, "ARP_1", "SCADA")->contains("backup"));   // its rule names no backup
    // Sized like the link: within the utilisation target when it carries the 200 messages per second of the link
    std::map<std::string, json> rows;
    for (const auto& row : network.report.at("elements")) rows[row.at("element").get<std::string>()] = row;
    const json& backup = rows.at("S1_1 -> ARP_1").at("backup");
    EXPECT_EQ(backup.at("profile"), "radio_narrowband");
    EXPECT_LE(backup.at("utilisation").get<double>(), 0.6 + 1e-9);
    EXPECT_GT(backup.at("utilisation").get<double>(), 0.0);
    EXPECT_TRUE(backup.contains("mean_seconds"));
    const double drawn_rate = generateNetwork(withGenerator(treeGraph(2, 3), [] { json g = backupGenerator(); g.erase("traffic"); return g; }()))
                                  .config.at("links_characteristics")[0].at("backup").at("delay_function").at("link_rate_bps").get<double>();
    bool backup_adjusted = false;
    for (const auto& change : network.report.at("adjusted_for_load"))
        if (change.at("element") == "S1_1 -> ARP_1 (backup)") backup_adjusted = true;
    EXPECT_TRUE(backup_adjusted) << "a narrowband radio at " << drawn_rate << " bit/s cannot carry 200 messages per second";
    EXPECT_GT(network.report.at("summary").at("highest_backup_utilisation").get<double>(), 0.0);
    // The backup profile is counted among the profiles used
    EXPECT_EQ(network.report.at("profiles").at("radio_narrowband"), 12);
    // The keys of the generator are not left on the links
    for (const auto& link : network.config.at("links")) {
        EXPECT_FALSE(link.contains("backup_type"));
        EXPECT_FALSE(link.contains("backup_switchover"));
    }
}

TEST(Generator, ALinkHintGivesItsOwnBackupAndABackupChangesNoOtherDraw) {
    json graph = treeGraph(2, 3);
    graph["links"][0]["link_type"] = "wan_iec104";
    graph["links"][0]["backup_type"] = "satellite_vsat";
    graph["links"][0]["backup_switchover"] = 0;
    const auto with_backup = generateNetwork(withGenerator(graph, kTypicalHints));
    const auto without = generateNetwork(withGenerator(treeGraph(2, 3), kTypicalHints));
    const json& entry = *entryOf(with_backup.config, "S1_1", "ARP_1");
    ASSERT_TRUE(entry.contains("backup"));
    EXPECT_EQ(entry.at("backup").at("switchover"), 0);
    EXPECT_EQ(entry.at("_profile"), "wan_iec104");
    EXPECT_FALSE(entryOf(with_backup.config, "S1_2", "ARP_1")->contains("backup"));
    // Everything else is as without the backup
    json stripped = with_backup.config;
    for (auto& c : stripped.at("links_characteristics")) c.erase("backup");
    stripped.erase("_generated");
    json reference = without.config;
    reference.erase("_generated");
    EXPECT_EQ(stripped, reference);
}

TEST(Generator, ABackupIsRefusedWithoutItsSwitchoverOrWithAnUnknownProfile) {
    json generator = kTypicalHints;
    generator["link_profiles"][0]["backup_type"] = "radio_narrowband";
    EXPECT_THROW(generateNetwork(withGenerator(treeGraph(1, 1), generator)), std::invalid_argument);
    generator["link_profiles"][0]["backup_switchover"] = -1;
    EXPECT_THROW(generateNetwork(withGenerator(treeGraph(1, 1), generator)), std::invalid_argument);
    generator["link_profiles"][0]["backup_switchover"] = 1;
    generator["link_profiles"][0]["backup_type"] = "no_such_profile";
    EXPECT_THROW(generateNetwork(withGenerator(treeGraph(1, 1), generator)), std::invalid_argument);
    generator["link_profiles"][0].erase("backup_type");
    EXPECT_THROW(generateNetwork(withGenerator(treeGraph(1, 1), generator)), std::invalid_argument);
}

TEST(Generator, ABackupHintOnALinkWithoutAProfileIsRefusedWithWhatToWrite) {
    // No rule, hint or default gives the link a profile: the backup it asks for cannot be given
    json generator = kTypicalHints;
    generator.erase("link_profiles");
    json graph = treeGraph(1, 1);
    graph["links"][0]["backup_type"] = "satellite_vsat";
    graph["links"][0]["backup_switchover"] = 2;
    try {
        generateNetwork(withGenerator(graph, generator));
        ADD_FAILURE() << "accepted";
    } catch (const std::invalid_argument& e) {
        EXPECT_NE(std::string(e.what()).find("'link_type'"), std::string::npos) << e.what();
        EXPECT_NE(std::string(e.what()).find("'default_link_profile'"), std::string::npos) << e.what();
    }
    // With a profile from the default, it has its backup
    generator["default_link_profile"] = "wan_iec104";
    const auto network = generateNetwork(withGenerator(graph, generator));
    EXPECT_TRUE(entryOf(network.config, "S1_1", "ARP_1")->contains("backup"));
}

TEST(Generator, ALinkWithADirectionGivenByHandHasABackupOnlyIfTheHandWrittenOneHasOne) {
    json generator = kTypicalHints;
    generator["link_profiles"][0]["backup_type"] = "radio_narrowband";
    generator["link_profiles"][0]["backup_switchover"] = 5;
    const json by_hand = {{"from", "S1_1"}, {"to", "ARP_1"}, {"delay_function", {{"type", "fixed"}, {"delay", 0.1}}}};
    json graph = treeGraph(1, 2);
    graph["links_characteristics"] = {by_hand};
    auto network = generateNetwork(withGenerator(graph, generator));
    EXPECT_EQ(*entryOf(network.config, "S1_1", "ARP_1"), by_hand);
    EXPECT_FALSE(entryOf(network.config, "ARP_1", "S1_1")->contains("backup"));  // not a one-way backup
    EXPECT_TRUE(entryOf(network.config, "ARP_1", "S1_2")->contains("backup"));   // the other links have theirs
    // The hand-written direction has a backup of its own: the generated direction has its backup too
    json with_backup = by_hand;
    with_backup["backup"] = {{"switchover", 1}, {"delay_function", {{"type", "fixed"}, {"delay", 0.6}}}};
    graph["links_characteristics"] = {with_backup};
    network = generateNetwork(withGenerator(graph, generator));
    EXPECT_EQ(*entryOf(network.config, "S1_1", "ARP_1"), with_backup);
    EXPECT_TRUE(entryOf(network.config, "ARP_1", "S1_1")->contains("backup"));
}

TEST(Generator, RefusesAGraphThatIsNotATreeOrHasNoSource) {
    json graph = treeGraph();
    graph["links"].push_back({{"from", "ARP_1"}, {"fromtype", "ARP"}, {"to", "ARP_2"}, {"totype", "ARP"}});
    json generator = kTypicalHints;
    generator["traffic"] = {{"messages_per_second", {{"RTU", 10}}}};
    EXPECT_THROW(generateNetwork(withGenerator(graph, generator)), std::invalid_argument);
    generator["traffic"] = {{"messages_per_second", {{"IED", 10}}}};
    EXPECT_THROW(generateNetwork(withGenerator(treeGraph(), generator)), std::invalid_argument);
    generator["traffic"] = {{"messages_per_second", {{"RTU", 10}}}, {"sink_type", "CC"}};
    EXPECT_THROW(generateNetwork(withGenerator(treeGraph(), generator)), std::invalid_argument);
    generator["traffic"] = {{"messages_per_second", {{"RTU", -1}}}};
    EXPECT_THROW(generateNetwork(withGenerator(treeGraph(), generator)), std::invalid_argument);
    generator["traffic"] = {{"messages_per_second", {{"RTU", 10}}}, {"coupling_step", -1}};
    EXPECT_THROW(generateNetwork(withGenerator(treeGraph(), generator)), std::invalid_argument);
    generator["traffic"] = {{"messages_per_second", {{"RTU", 10}}}, {"message_size_bytes", 0}};
    EXPECT_THROW(generateNetwork(withGenerator(treeGraph(), generator)), std::invalid_argument);
    generator["traffic"] = {{"messages_per_second", {{"RTUU", 10}}}};
    EXPECT_THROW(generateNetwork(withGenerator(treeGraph(), generator)), std::invalid_argument);
    generator["traffic"] = {{"messages_per_second_by_node", {{"substatoin_1", 10}}}};
    EXPECT_THROW(generateNetwork(withGenerator(treeGraph(), generator)), std::invalid_argument);
}

TEST(Generator, UnknownDelayFunctionsMakeThePathExplicitlyUnanalysable) {
    json graph = treeGraph(1, 1);
    graph["nodes_characteristics"] = {{{"node", "ARP_1"}, {"delay_function", {{"type", "fixed"}, {"delay", 0.1}}}}};
    json generator = kTypicalHints;
    generator["traffic"] = {{"messages_per_second", {{"RTU", 10}}}};
    const auto network = generateNetwork(withGenerator(graph, generator));
    const auto& summary = network.report.at("summary");
    EXPECT_FALSE(summary.at("unanalysable_elements").empty());
    EXPECT_EQ(summary.at("unanalysable_paths"), json::array({"S1_1"}));
    EXPECT_FALSE(summary.contains("mean_path_seconds"));
    EXPECT_FALSE(network.report.at("paths").at(0).contains("mean_seconds"));
}

// ---------------------------------------------------------------------------------------------------------------------
// Combined drop function
// ---------------------------------------------------------------------------------------------------------------------

TEST(CombinedDrop, LosesWhenAnyFunctionLosesAndIsAvailableWhenAllAre) {
    // A scheduled outage on [10, 20) and a loss of 30 % at all times
    const json outage = {{"type", "outage_repair"}, {"first_transition_at", 10.0}, {"up_duration", {{"type", "fixed"}, {"value", 1e9}}}, {"down_duration", {{"type", "fixed"}, {"value", 10.0}}}};
    auto combined = makeDrop({{"type", "combined"}, {"functions", {{{"type", "random"}, {"value", 0.3}}, outage}}});
    EXPECT_FALSE(combined->makesUnavailable());
    EXPECT_DOUBLE_EQ(combined->nextAvailabilityTransition(0.0), 10.0);
    int lost_before = 0, lost_during = 0;
    for (int i = 0; i < 10000; i++) lost_before += combined->apply(i * 0.001);
    EXPECT_NEAR(lost_before / 10000.0, 0.3, 0.02);
    EXPECT_FALSE(combined->availableAt(10.0));
    EXPECT_TRUE(combined->makesUnavailable());
    EXPECT_DOUBLE_EQ(combined->nextAvailabilityTransition(10.0), 20.0);
    for (int i = 0; i < 1000; i++) lost_during += combined->apply(10.0 + i * 0.001);
    EXPECT_EQ(lost_during, 1000);
    EXPECT_TRUE(combined->availableAt(20.0));
    EXPECT_EQ(combined->state(0.0).at("functions").size(), 2u);
    EXPECT_THROW(makeDrop({{"type", "combined"}, {"functions", json::array()}}), std::invalid_argument);
    EXPECT_THROW(makeDrop({{"type", "combined"}}), std::invalid_argument);
}

TEST(CombinedDrop, RefusesAPatternAsOneOfItsFunctions) {
    // A pattern inside a combined function could never be cleared: it is sent on its own, over the function of the element
    for (const char* name : {"failure", "clear"}) {
        try {
            makeDrop({{"type", "combined"}, {"functions", {{{"type", "random"}, {"value", 0.1}}, {{"type", "pattern"}, {"pattern", name}}}}});
            FAIL() << name << " accepted";
        } catch (const std::invalid_argument& e) {
            EXPECT_NE(std::string(e.what()).find("send the pattern as the drop function itself"), std::string::npos) << e.what();
        }
    }
}

TEST(CombinedDrop, DumpAndRestoreContinuesIdentically) {
    const json wan = builtinProfiles().at("wan_iec104").at("drop_function");
    auto a = makeDrop(generator::resolveDraws(wan, 3, "link:A|B", "drop_function"));
    for (int i = 0; i < 5000; i++) a->apply(i * 0.01);
    auto b = loadFromString<std::shared_ptr<DropFunction>>(saveToString(a));
    for (int i = 5000; i < 20000; i++) ASSERT_EQ(a->apply(i * 0.01), b->apply(i * 0.01)) << i;
    EXPECT_EQ(a->state(0.0), b->state(0.0));
}

// ---------------------------------------------------------------------------------------------------------------------
// Drop patterns
// ---------------------------------------------------------------------------------------------------------------------

TEST(DropPattern, FailureTakesTheElementOutOfServiceForItsDurationThenTheBaseIsBack) {
    // Base: a link that loses every message arriving in [200, 300) (a scheduled outage of its own)
    const json base_config = {{"type", "outage_repair"}, {"first_transition_at", 200.0}, {"up_duration", {{"type", "fixed"}, {"value", 1e9}}}, {"down_duration", {{"type", "fixed"}, {"value", 100.0}}}};
    auto base = makeDrop(base_config);
    // Command applied at t = 50: failure 5 s later, for 60 s
    auto failed = makeDrop({{"type", "pattern"}, {"pattern", "major_router_failure"}, {"delay", 5}, {"duration", 60}}, 50.0, base);
    EXPECT_FALSE(failed->makesUnavailable());
    EXPECT_FALSE(failed->apply(54.9));
    EXPECT_DOUBLE_EQ(failed->nextAvailabilityTransition(50.0), 55.0);
    EXPECT_FALSE(failed->availableAt(55.0));
    EXPECT_TRUE(failed->makesUnavailable());
    EXPECT_TRUE(failed->apply(55.0));
    EXPECT_TRUE(failed->apply(114.9));
    EXPECT_DOUBLE_EQ(failed->nextAvailabilityTransition(55.0), 115.0);
    EXPECT_TRUE(failed->availableAt(115.0));
    EXPECT_FALSE(failed->apply(115.0));
    // The base carries on underneath: its own outage is still there
    EXPECT_DOUBLE_EQ(failed->nextAvailabilityTransition(115.0), 200.0);
    EXPECT_FALSE(failed->availableAt(200.0));
    EXPECT_TRUE(failed->apply(250.0));
    EXPECT_TRUE(failed->availableAt(300.0));
    EXPECT_FALSE(failed->apply(300.0));
    EXPECT_EQ(failed->state(0.0).at("pattern"), "major_router_failure");
}

TEST(DropPattern, ImmediateFailureWithoutDurationLastsUntilCleared) {
    auto base = makeDrop({{"type", "random"}, {"value", 0.0}});
    auto failed = makeDrop({{"type", "pattern"}, {"pattern", "failure"}}, 10.0, base);
    EXPECT_TRUE(failed->makesUnavailable());   // at once: the element is reported unavailable when the command is applied
    EXPECT_TRUE(failed->apply(1e6));
    EXPECT_FALSE(std::isfinite(failed->nextAvailabilityTransition(10.0)));
    // "clear" gives the element its own function back, the very same object
    auto cleared = makeDrop({{"type", "pattern"}, {"pattern", "clear"}}, 20.0, failed);
    EXPECT_EQ(cleared, base);
    // On an element that had nothing, a pattern works too and "clear" leaves a function that loses nothing
    auto alone = makeDrop({{"type", "pattern"}, {"pattern", "failure"}, {"duration", 5}}, 0.0, nullptr);
    EXPECT_TRUE(alone->apply(1.0));
    EXPECT_FALSE(alone->apply(6.0));
    auto nothing = makeDrop({{"type", "pattern"}, {"pattern", "clear"}}, 1.0, alone);
    EXPECT_FALSE(nothing->apply(2.0));
    EXPECT_FALSE(nothing->makesUnavailable());
}

TEST(DropPattern, ANewPatternKeepsTheRunningOnesAndForgetsTheFinishedOnes) {
    auto base = makeDrop({{"type", "random"}, {"value", 0.0}});
    auto first = makeDrop({{"type", "pattern"}, {"pattern", "failure"}, {"duration", 100}}, 0.0, base);
    // While the failure runs, a loss pattern is added: the failure still ends at 100
    auto second = makeDrop({{"type", "pattern"}, {"pattern", "packet_loss"}, {"rate", 0.9}, {"duration", 20}}, 90.0, first);
    EXPECT_TRUE(second->makesUnavailable());
    EXPECT_TRUE(second->apply(95.0));
    EXPECT_DOUBLE_EQ(second->nextAvailabilityTransition(90.0), 100.0);
    EXPECT_TRUE(second->availableAt(100.0));
    int lost = 0;
    for (int i = 0; i < 1000; i++) lost += second->apply(100.0 + i * 0.01);   // the loss pattern, until 110
    EXPECT_NEAR(lost, 900, 40);
    EXPECT_FALSE(second->apply(111.0));
    // A loss of (almost) everything is an unavailability, as for the "random" function, and it ends with the pattern
    auto total = makeDrop({{"type", "pattern"}, {"pattern", "packet_loss"}, {"rate", 1.0}, {"duration", 20}}, 300.0, base);
    EXPECT_TRUE(total->makesUnavailable());
    EXPECT_DOUBLE_EQ(total->nextAvailabilityTransition(300.0), 320.0);
    EXPECT_TRUE(total->availableAt(320.0));
    // After both are over, a third one is laid directly over the base
    auto third = makeDrop({{"type", "pattern"}, {"pattern", "failure"}, {"duration", 1}}, 200.0, second);
    EXPECT_EQ(std::dynamic_pointer_cast<WindowedDrop>(third)->base(), base);
}

TEST(DropPattern, FlappingAlternatesAndPacketLossHasTheRequestedRate) {
    auto flapping = makeDrop({{"type", "pattern"}, {"pattern", "flapping"}, {"mean_up", 4.0}, {"mean_down", 1.0}, {"duration", 5000}}, 100.0, nullptr);
    EXPECT_TRUE(flapping->makesUnavailable() || !flapping->availableAt(100.0));   // starts out of service
    int transitions = 0, lost = 0;
    double t = 100.0;
    while (true) {
        const double next = flapping->nextAvailabilityTransition(t);
        if (!(next < 5100.0)) break;
        t = next;
        flapping->availableAt(t);
        transitions++;
    }
    EXPECT_NEAR(transitions, 2 * 5000 / 5.0, 300);   // one cycle every 5 s on average
    auto flapping2 = makeDrop({{"type", "pattern"}, {"pattern", "flapping"}, {"mean_up", 4.0}, {"mean_down", 1.0}, {"duration", 5000}}, 100.0, nullptr);
    for (int i = 0; i < 50000; i++) lost += flapping2->apply(100.0 + i * 0.1);
    EXPECT_NEAR(lost / 50000.0, 0.2, 0.03);          // out of service one fifth of the time
    EXPECT_FALSE(flapping2->apply(5100.5));

    auto independent = makeDrop({{"type", "pattern"}, {"pattern", "packet_loss"}, {"rate", 0.1}}, 0.0, nullptr);
    auto bursty = makeDrop({{"type", "pattern"}, {"pattern", "packet_loss"}, {"rate", 0.1}, {"mean_burst", 2.0}}, 0.0, nullptr);
    int lost_independent = 0, lost_bursty = 0, runs = 0;
    bool previous = false;
    for (int i = 0; i < 400000; i++) {
        lost_independent += independent->apply(i * 0.05);
        const bool l = bursty->apply(i * 0.05);
        lost_bursty += l;
        if (l && !previous) runs++;
        previous = l;
    }
    EXPECT_NEAR(lost_independent / 400000.0, 0.1, 0.005);
    EXPECT_NEAR(lost_bursty / 400000.0, 0.1, 0.015);
    EXPECT_NEAR(lost_bursty * 0.05 / runs, 2.0, 0.3);   // bursts of 2 s on average
    EXPECT_FALSE(bursty->makesUnavailable());
}

TEST(DropPattern, InvalidPatternsAreRefusedWithAnExplicitMessage) {
    auto message = [](const json& pattern) -> std::string {
        try {
            makeDrop(pattern);
        } catch (const std::invalid_argument& e) {
            return e.what();
        }
        return "";
    };
    EXPECT_NE(message({{"type", "pattern"}, {"pattern", "meteor"}}).find("Unknown drop pattern 'meteor'"), std::string::npos);
    EXPECT_NE(message({{"type", "pattern"}, {"pattern", "ddos"}}).find("delay_function"), std::string::npos);
    EXPECT_NE(message({{"type", "pattern"}, {"pattern", "failure"}, {"durration", 5}}).find("unknown parameter 'durration'"), std::string::npos);
    EXPECT_NE(message({{"type", "pattern"}, {"pattern", "failure"}, {"duration", 0}}).find("'duration' must be positive"), std::string::npos);
    EXPECT_NE(message({{"type", "pattern"}, {"pattern", "packet_loss"}}).find("'rate'"), std::string::npos);
    EXPECT_NE(message({{"type", "pattern"}, {"pattern", "packet_loss"}, {"rate", 1.5}}).find("]0, 1]"), std::string::npos);
    EXPECT_NE(message({{"type", "pattern"}}).find("\"pattern\" name"), std::string::npos);
}

TEST(DropPattern, DumpAndRestoreInTheMiddleOfAPatternContinuesIdentically) {
    const json wan = builtinProfiles().at("cellular_lte").at("drop_function");
    auto base = makeDrop(generator::resolveDraws(wan, 3, "link:A|B", "drop_function"));
    for (int i = 0; i < 1000; i++) base->apply(i * 0.01);
    auto a = makeDrop({{"type", "pattern"}, {"pattern", "flapping"}, {"mean_up", 2.0}, {"mean_down", 0.5}, {"duration", 60}}, 10.0, base);
    for (int i = 1000; i < 3000; i++) a->apply(i * 0.01);
    auto b = loadFromString<std::shared_ptr<DropFunction>>(saveToString(a));
    for (int i = 3000; i < 12000; i++) {
        ASSERT_EQ(a->apply(i * 0.01), b->apply(i * 0.01)) << i;
        ASSERT_EQ(a->nextAvailabilityTransition(i * 0.01), b->nextAvailabilityTransition(i * 0.01)) << i;
        ASSERT_EQ(a->availableAt(i * 0.01), b->availableAt(i * 0.01)) << i;
    }
}

// ---------------------------------------------------------------------------------------------------------------------
// Delay patterns on a queue
// ---------------------------------------------------------------------------------------------------------------------

TEST(QueuePattern, DdosIsExactlyTheFloodItStandsFor) {
    const json description = {{"type", "queue"}, {"link_rate_bps", 256000}, {"message_size_bytes", 60}, {"propagation_delay", 0.005}, {"max_backlog_seconds", 2.0}};
    auto by_pattern = makeQueue(description), by_hand = makeQueue(description);
    json pattern = {{"type", "pattern"}, {"pattern", "ddos"}, {"intensity", 1.5}, {"ramp", 10}, {"delay", 5}, {"duration", 30}};
    json update = {{"type", "queue"}, {"update", true},
                   {"background_load", {{"type", "linear"}, {"times", {40.0, 50.0, std::nextafter(70.0, -std::numeric_limits<double>::infinity()), 70.0}},
                                        {"values", {0.0, 1.5, 1.5, 0.0}}}}};
    for (int i = 0; i < 350; i++) ASSERT_EQ(delayAt(*by_pattern, i * 0.1), delayAt(*by_hand, i * 0.1));
    ASSERT_TRUE(by_pattern->reconfigure(pattern, description, 35.0, true));
    ASSERT_TRUE(by_hand->reconfigure(update, description, 35.0, true));
    EXPECT_EQ(pattern.at("background_load"), update.at("background_load"));   // what the element now records as its description
    EXPECT_EQ(pattern.at("link_rate_bps"), 256000);
    int lost_count = 0;
    double longest = 0;
    for (int i = 350; i < 900; i++) {
        bool lost_a = false, lost_b = false;
        const double a = delayAt(*by_pattern, i * 0.1, &lost_a), b = delayAt(*by_hand, i * 0.1, &lost_b);
        ASSERT_EQ(a, b) << i;
        ASSERT_EQ(lost_a, lost_b) << i;
        lost_count += lost_a;
        if (!lost_a) longest = std::max(longest, a);
    }
    EXPECT_GT(lost_count, 50);       // the 2 s buffer fills
    EXPECT_GT(longest, 1.9);
    EXPECT_NEAR(delayAt(*by_pattern, 95.0), 0.001875 + 0.005, 1e-9);   // and it is over by itself
    EXPECT_EQ(by_pattern->state(0.0).at("live_changes"), 1);
}

TEST(QueuePattern, DegradedCapacityAndLatencyComeBackToNominal) {
    json description = {{"type", "queue"}, {"link_rate_bps", 64000}, {"message_size_bytes", 80}, {"propagation_delay", 0.01}};
    auto q = makeQueue(description);
    EXPECT_NEAR(delayAt(*q, 1.0), 0.01 + 0.01, 1e-12);
    // Backup path at a tenth of the rate and 50 ms more, from t = 10 to t = 40
    json degraded = {{"type", "pattern"}, {"pattern", "degraded_capacity"}, {"factor", 0.1}, {"extra_delay", 0.05}, {"duration", 30}};
    ASSERT_TRUE(q->reconfigure(degraded, description, 10.0, true));
    description = degraded;
    EXPECT_NEAR(delayAt(*q, 9.0), 0.02, 1e-12);            // an earlier arrival is not concerned
    EXPECT_NEAR(delayAt(*q, 20.0), 0.1 + 0.06, 1e-12);
    EXPECT_NEAR(delayAt(*q, 45.0), 0.02, 1e-12);
    // A second pattern while the first one is recorded: the nominal values are still the original ones
    json slow = {{"type", "pattern"}, {"pattern", "latency"}, {"extra_delay", 0.2}};
    ASSERT_TRUE(q->reconfigure(slow, description, 50.0, true));
    description = slow;
    EXPECT_NEAR(delayAt(*q, 60.0), 0.01 + 0.21, 1e-12);
    EXPECT_NEAR(delayAt(*q, 1e5), 0.01 + 0.21, 1e-9);     // no duration: until cleared
    json clear = {{"type", "pattern"}, {"pattern", "clear"}};
    ASSERT_TRUE(q->reconfigure(clear, description, 2e5, true));
    EXPECT_NEAR(delayAt(*q, 2e5 + 1), 0.02, 1e-9);
    EXPECT_EQ(clear.at("link_rate_bps"), 64000);
    EXPECT_EQ(clear.at("propagation_delay"), 0.01);
    EXPECT_FALSE(clear.contains("_nominal"));
    EXPECT_FALSE(clear.contains("background_load"));
}

TEST(QueuePattern, ClearOnAQueueWithoutPatternLeavesItAsItIs) {
    const json description = {{"type", "queue"}, {"link_rate_bps", 64000}, {"message_size_bytes", 80}, {"propagation_delay", 0.01}};
    auto q = makeQueue(description), twin = makeQueue(description);
    json clear = {{"type", "pattern"}, {"pattern", "clear"}};
    ASSERT_TRUE(q->reconfigure(clear, description, 5.0, true));
    EXPECT_EQ(clear, description);  // the description of the queue, unchanged
    for (int i = 0; i < 200; i++) ASSERT_EQ(delayAt(*q, 5.0 + i * 0.005), delayAt(*twin, 5.0 + i * 0.005));
    json wrong = {{"type", "pattern"}, {"pattern", "clear"}, {"duration", 5}, {"speed", 2}};
    EXPECT_THROW(q->reconfigure(wrong, description, 6.0, true), std::invalid_argument);
}

TEST(QueuePattern, ClearGivesTheQueueItsOwnBackgroundLoadBack) {
    // A background load of 30 % that is part of the description of the queue, not of a pattern
    const json description = {{"type", "queue"}, {"link_rate_bps", 64000}, {"message_size_bytes", 80}, {"background_load", 0.3}};
    auto q = makeQueue(description);
    // No pattern acts on the queue: "clear" leaves it as it is
    json clear = {{"type", "pattern"}, {"pattern", "clear"}};
    ASSERT_TRUE(q->reconfigure(clear, description, 5.0, true));
    EXPECT_EQ(clear, description);
    // A flood replaces the load for a while; "clear" gives the queue its own load back
    json flood = {{"type", "pattern"}, {"pattern", "ddos"}, {"intensity", 2.0}, {"ramp", 0}};
    ASSERT_TRUE(q->reconfigure(flood, clear, 10.0, true));
    EXPECT_NE(flood.at("background_load"), 0.3);
    json clear_flood = {{"type", "pattern"}, {"pattern", "clear"}};
    ASSERT_TRUE(q->reconfigure(clear_flood, flood, 20.0, true));
    EXPECT_EQ(clear_flood, description);
    // A flood with a duration starts from that load and comes back to it
    json window = {{"type", "pattern"}, {"pattern", "ddos"}, {"intensity", 2.0}, {"ramp", 0}, {"delay", 1}, {"duration", 10}};
    ASSERT_TRUE(q->reconfigure(window, clear_flood, 30.0, true));
    EXPECT_EQ(window.at("background_load").at("values"), json({0.3, 2.0, 0.3}));
    // A load that already varies in time cannot be given back: the full description is needed, as for the link rate
    const json varying = {{"type", "queue"}, {"link_rate_bps", 64000}, {"background_load", {{"type", "step"}, {"time", 5}, {"before", 0.1}, {"after", 0.2}}}};
    auto v = makeQueue(varying);
    json flood_varying = {{"type", "pattern"}, {"pattern", "flood"}};
    EXPECT_THROW(v->reconfigure(flood_varying, varying, 0.0, true), std::invalid_argument);
    // A queue without a load of its own has none after a flood and a "clear"
    const json bare = {{"type", "queue"}, {"link_rate_bps", 64000}};
    auto b = makeQueue(bare);
    json flood_bare = {{"type", "pattern"}, {"pattern", "flood"}, {"duration", 10}};
    ASSERT_TRUE(b->reconfigure(flood_bare, bare, 0.0, true));
    json clear_bare = {{"type", "pattern"}, {"pattern", "clear"}};
    ASSERT_TRUE(b->reconfigure(clear_bare, flood_bare, 5.0, true));
    EXPECT_EQ(clear_bare, bare);
}

TEST(QueuePattern, AFloodInBurstsAndAStallGiveTheQueueItsOwnLoadAndPauseBack) {
    // A background load of 30 % and a pause of the servers that are part of the description of the queue
    const json description = {{"type", "queue"}, {"link_rate_bps", 64000}, {"message_size_bytes", 80}, {"background_load", 0.3},
                              {"pause", {{"start", 1.0}, {"end", 2.0}}}};
    auto q = makeQueue(description);
    // A flood in bursts replaces the load until "clear", which gives the queue its own load back
    json bursts = {{"type", "pattern"}, {"pattern", "pulsed_flood"}, {"period", 2.0}, {"intensity", 2.0}};
    ASSERT_TRUE(q->reconfigure(bursts, description, 10.0, true));
    json clear_bursts = {{"type", "pattern"}, {"pattern", "clear"}};
    ASSERT_TRUE(q->reconfigure(clear_bursts, bursts, 20.0, true));
    EXPECT_EQ(clear_bursts, description);
    // With a duration the load goes from that of the queue to the bursts and back to it
    json window = {{"type", "pattern"}, {"pattern", "pulsed_flood"}, {"period", 2.0}, {"intensity", 2.0}, {"delay", 1}, {"duration", 4}};
    ASSERT_TRUE(q->reconfigure(window, clear_bursts, 30.0, true));
    EXPECT_EQ(window.at("background_load").at("values"), json({0.3, 2.0, 0.3, 2.0, 0.3}));
    // And so with a ramp, and for a flood that comes back over a recovery
    json ramp = {{"type", "pattern"}, {"pattern", "pulsed_flood"}, {"period", 2.0}, {"intensity", 2.0}, {"ramp", 0.5}, {"duration", 2}};
    ASSERT_TRUE(q->reconfigure(ramp, clear_bursts, 40.0, true));
    EXPECT_EQ(ramp.at("background_load").at("values"), json({0.3, 2.0, 2.0, 0.3}));
    json recovery = {{"type", "pattern"}, {"pattern", "ddos"}, {"intensity", 2.0}, {"ramp", 0}, {"duration", 5}, {"recovery", 2}};
    ASSERT_TRUE(q->reconfigure(recovery, clear_bursts, 50.0, true));
    EXPECT_EQ(recovery.at("background_load").at("values"), json({0.3, 2.0, 2.0, 0.3}));
    // A stall replaces the pause; "clear" gives the queue its own pause back
    json stall = {{"type", "pattern"}, {"pattern", "stall"}, {"duration", 5}};
    ASSERT_TRUE(q->reconfigure(stall, clear_bursts, 60.0, true));
    EXPECT_EQ(stall.at("pause"), json({{"start", 60.0}, {"end", 65.0}}));
    json clear_stall = {{"type", "pattern"}, {"pattern", "clear"}};
    ASSERT_TRUE(q->reconfigure(clear_stall, stall, 62.0, true));
    EXPECT_EQ(clear_stall, description);
    // A load that already varies in time, or a pause of the queue still to come, cannot be given back
    const json varying = {{"type", "queue"}, {"link_rate_bps", 64000}, {"background_load", {{"type", "step"}, {"time", 5}, {"before", 0.1}, {"after", 0.2}}}};
    auto v = makeQueue(varying);
    json bursts_varying = {{"type", "pattern"}, {"pattern", "pulsed_flood"}, {"period", 2.0}};
    EXPECT_THROW(v->reconfigure(bursts_varying, varying, 0.0, true), std::invalid_argument);
    const json to_come = {{"type", "queue"}, {"link_rate_bps", 64000}, {"pause", {{"start", 100.0}, {"end", 110.0}}}};
    auto c = makeQueue(to_come);
    json stall_before = {{"type", "pattern"}, {"pattern", "stall"}, {"duration", 5}};
    EXPECT_THROW(c->reconfigure(stall_before, to_come, 0.0, true), std::invalid_argument);
    // A queue with neither has none after a flood in bursts, a stall and a "clear"
    const json bare = {{"type", "queue"}, {"link_rate_bps", 64000}};
    auto b = makeQueue(bare);
    json bursts_bare = {{"type", "pattern"}, {"pattern", "pulsed_flood"}, {"period", 2.0}};
    ASSERT_TRUE(b->reconfigure(bursts_bare, bare, 0.0, true));
    json stall_bare = {{"type", "pattern"}, {"pattern", "stall"}, {"duration", 5}};
    ASSERT_TRUE(b->reconfigure(stall_bare, bursts_bare, 1.0, true));
    json clear_bare = {{"type", "pattern"}, {"pattern", "clear"}};
    ASSERT_TRUE(b->reconfigure(clear_bare, stall_bare, 2.0, true));
    EXPECT_EQ(clear_bare, bare);
}

/** A queue and the description it has, kept as an element keeps it: each command is applied to the last description. */
struct DescribedQueue {
    std::shared_ptr<QueueDelay> queue;
    json description;
    explicit DescribedQueue(const json& d, double now = 0.0) : queue(makeQueue(d, 1, now)), description(d) {}
    void send(json command, double now) {
        ASSERT_TRUE(queue->reconfigure(command, description, now, true)) << command.dump();
        description = std::move(command);
    }
};

json queuePattern(const char* name, json parameters = json::object()) {
    json p = {{"type", "pattern"}, {"pattern", name}};
    for (const auto& [key, value] : parameters.items()) p[key] = value;
    return p;
}

TEST(QueuePattern, WhatIsWrittenByHandIsTheQueuesOwnValueAtAClear) {
    const json bare = {{"type", "queue"}, {"link_rate_bps", 64000}, {"message_size_bytes", 80}};
    const auto by_hand = [](const char* key, json value) { return json({{"type", "queue"}, {"update", true}, {key, value}}); };
    // A load written by hand during a flood takes its place: the queue keeps it after "clear", and records nothing more
    DescribedQueue flood(bare);
    flood.send(queuePattern("ddos", {{"ramp", 0}}), 10.0);
    flood.send(by_hand("background_load", 0.5), 11.0);
    json with_load = bare;
    with_load["background_load"] = 0.5;
    EXPECT_EQ(flood.description, with_load);
    flood.send(queuePattern("clear"), 12.0);
    EXPECT_EQ(flood.description, with_load);
    // A pause written by hand during a stall
    DescribedQueue stall(bare);
    stall.send(queuePattern("stall", {{"duration", 5}}), 10.0);
    stall.send(by_hand("pause", {{"start", 20.0}, {"end", 30.0}}), 11.0);
    stall.send(queuePattern("clear"), 12.0);
    EXPECT_EQ(stall.description.value("pause", json()), json({{"start", 20.0}, {"end", 30.0}}));
    // A rate written by hand during a degraded capacity; the added delay of the pattern, still in force, is given back
    json own = bare;
    own["propagation_delay"] = 0.01;
    DescribedQueue rate(own);
    rate.send(queuePattern("degraded_capacity", {{"factor", 0.5}, {"extra_delay", 0.1}}), 10.0);
    rate.send(by_hand("link_rate_bps", 1000000), 11.0);
    EXPECT_EQ(rate.description.at("_patterns").at(0).at("sets"), json({"propagation_delay"}));
    EXPECT_EQ(rate.description.at("_nominal"), json({{"propagation_delay", 0.01}}));
    rate.send(queuePattern("clear"), 12.0);
    json own_rate = own;
    own_rate["link_rate_bps"] = 1000000;
    EXPECT_EQ(rate.description, own_rate);
    // A stall that is over, then a pause written by hand for later: a second stall would replace it, and is refused
    DescribedQueue later(bare);
    later.send(queuePattern("stall", {{"duration", 2}}), 10.0);
    later.send(by_hand("pause", {{"start", 100.0}, {"end", 110.0}}), 20.0);
    EXPECT_FALSE(later.description.contains("_nominal"));  // no pattern in force: nothing is kept to give back
    json second = queuePattern("stall", {{"duration", 2}});
    EXPECT_THROW(later.queue->reconfigure(second, later.description, 30.0, true), std::invalid_argument);
    later.send(queuePattern("clear"), 31.0);
    EXPECT_EQ(later.description.value("pause", json()), json({{"start", 100.0}, {"end", 110.0}}));
}

TEST(QueuePattern, AnUpdateAfterThePatternsHaveEndedGivesBackWhatTheyChanged) {
    // Patterns that have ended leave their parameters as time functions, at their final values: an update written by
    // hand then gives back the queue's own values, as "clear" would, and the next pattern finds constants again
    const json own = {{"type", "queue"}, {"link_rate_bps", 64000}, {"message_size_bytes", 80}, {"background_load", 0.2}};
    DescribedQueue q(own);
    q.send(queuePattern("degraded_capacity", {{"factor", 0.5}, {"extra_delay", 0.1}, {"duration", 5}, {"recovery", 2}}), 10.0);
    q.send(queuePattern("latency", {{"extra_delay", 0.2}, {"duration", 5}}), 11.0);
    EXPECT_FALSE(q.description.at("link_rate_bps").is_number());
    q.send({{"type", "queue"}, {"update", true}, {"background_load", 0.3}}, 20.0);
    json expected = own;
    expected["background_load"] = 0.3;
    EXPECT_EQ(q.description, expected);
    q.send(queuePattern("degraded_capacity", {{"factor", 0.5}, {"duration", 5}}), 30.0);
    q.send(queuePattern("latency", {{"extra_delay", 0.2}, {"duration", 5}}), 31.0);
    q.send(queuePattern("clear"), 32.0);
    EXPECT_EQ(q.description, expected);
    // An update while a pattern is in force leaves the parameters of that pattern to it
    DescribedQueue r(own);
    r.send(queuePattern("degraded_capacity", {{"factor", 0.5}, {"duration", 50}}), 10.0);
    r.send({{"type", "queue"}, {"update", true}, {"background_load", 0.3}}, 20.0);
    EXPECT_FALSE(r.description.at("link_rate_bps").is_number());
    EXPECT_EQ(r.description.at("_nominal"), json({{"link_rate_bps", 64000}}));
}

TEST(QueuePattern, AStallIsRefusedWhileAPauseOfTheQueueIsToComeOrInProgress) {
    // The stall replaces the pause of the queue at the command: a pause of the queue that ends at 12 would be cut at
    // 10 by a stall sent then, even one that starts at 20
    const json own = {{"type", "queue"}, {"link_rate_bps", 64000}, {"pause", {{"start", 5.0}, {"end", 12.0}}}};
    for (const double delay : {0.0, 10.0}) {
        auto q = makeQueue(own);
        json stall = queuePattern("stall", {{"delay", delay}, {"duration", 5}});
        try {
            q->reconfigure(stall, own, 10.0, true);
            ADD_FAILURE() << "a stall with a delay of " << delay << " s is accepted during the pause of the queue";
        } catch (const std::invalid_argument& e) {
            const std::string message = e.what();
            EXPECT_NE(message.find("a pause of this queue is to come or in progress until t = 12"), std::string::npos) << message;
            EXPECT_EQ(message.find("varies in time"), std::string::npos) << message;
        }
    }
    // Once that pause is over, from its end on, a stall takes its place
    for (const double now : {12.0, 13.0}) {
        DescribedQueue q(own);
        q.send(queuePattern("stall", {{"delay", 7}, {"duration", 5}}), now);
        EXPECT_EQ(q.description.at("pause"), json({{"start", now + 7}, {"end", now + 12}}));
    }
}

TEST(QueuePattern, AFloodStartsFromALoadOfTheQueueThatNoLongerChanges) {
    // The queue of the 4-bus example (scenarios_queueing.json): given at t = 40 in relative times, its flood is over at
    // 60.001 and its load is 0 from then on. A flood sent later starts from that load, comes back to it, and "clear"
    // gives it back as a constant
    const json example = {{"type", "queue"}, {"relative_times", true}, {"link_rate_bps", 256000}, {"message_size_bytes", 60}, {"propagation_delay", 0.005},
                          {"max_backlog_seconds", 2.0}, {"background_load", {{"type", "linear"}, {"times", {0, 10, 20, 20.001}}, {"values", {0.0, 1.5, 1.5, 0.0}}}}};
    for (const char* name : {"ddos", "pulsed_flood"}) {
        DescribedQueue q(example, 40.0);
        json flood = queuePattern(name, {{"ramp", 0}, {"duration", 4}, {"intensity", 2.0}});
        if (std::string(name) == "pulsed_flood") flood["period"] = 2.0;
        q.send(flood, 200.0);
        const json values = q.description.at("background_load").at("values");
        EXPECT_EQ(values.front(), 0.0) << name;
        EXPECT_EQ(values.back(), 0.0) << name;
        q.send(queuePattern("clear"), 201.0);
        EXPECT_EQ(q.description.at("background_load"), 0.0) << name;
    }
    // A load that has settled on 0.2 before the command
    const json settled = {{"type", "queue"}, {"link_rate_bps", 64000}, {"background_load", {{"type", "hold"}, {"times", {5, 15}}, {"values", {0.1, 0.4, 0.2}}}}};
    DescribedQueue q(settled);
    q.send(queuePattern("ddos", {{"ramp", 0}, {"delay", 5}, {"duration", 10}, {"intensity", 2.0}}), 15.0);
    EXPECT_EQ(q.description.at("background_load").at("values"), json({0.2, 2.0, 0.2}));
    q.send(queuePattern("clear"), 21.0);
    EXPECT_EQ(q.description.at("background_load"), 0.2);
    // A flood replaces the load of the queue at the command, whatever its delay: a load that still changes after the
    // command, or a periodic one, is refused with the time until which it changes
    const json periodic = {{"type", "queue"}, {"link_rate_bps", 64000},
                           {"background_load", {{"type", "periodic"}, {"period", 10}, {"interpolation", "hold"}, {"times", {5}}, {"values", {0.1, 0.2}}}}};
    const std::vector<std::tuple<json, double, const char*>> refused = {
        {settled, 0.0, "changes until t = 15"}, {settled, 10.0, "changes until t = 15"}, {periodic, 100.0, "never stops changing"}};
    for (const auto& [description, delay, why] : refused) {
        for (const char* name : {"ddos", "pulsed_flood"}) {
            auto r = makeQueue(description);
            json flood = queuePattern(name, {{"delay", delay}, {"duration", 10}});
            if (std::string(name) == "pulsed_flood") flood["period"] = 2.0;
            try {
                r->reconfigure(flood, description, 10.0, true);
                ADD_FAILURE() << name << " accepted on " << description.dump();
            } catch (const std::invalid_argument& e) {
                EXPECT_NE(std::string(e.what()).find(why), std::string::npos) << e.what();
            }
        }
    }
}

TEST(QueuePattern, ValidationLeavesTheQueueAsItWasAndInvalidPatternsAreRefused) {
    const json description = {{"type", "queue"}, {"link_rate_bps", 64000}, {"message_size_bytes", 80}};
    auto q = makeQueue(description), twin = makeQueue(description);
    json pattern = {{"type", "pattern"}, {"pattern", "ddos"}, {"intensity", 3.0}, {"ramp", 0}};
    ASSERT_TRUE(q->reconfigure(pattern, description, 5.0, false));   // validation only
    for (int i = 0; i < 200; i++) ASSERT_EQ(delayAt(*q, 5.0 + i * 0.05), delayAt(*twin, 5.0 + i * 0.05));
    json unknown = {{"type", "pattern"}, {"pattern", "meteor"}};
    EXPECT_THROW(q->reconfigure(unknown, description, 5.0, true), std::invalid_argument);
    json misplaced = {{"type", "pattern"}, {"pattern", "failure"}};
    EXPECT_THROW(q->reconfigure(misplaced, description, 5.0, true), std::invalid_argument);
    // A queue described by a service time has no link rate: its service rate is degraded; it can be flooded too
    const json node = {{"type", "queue"}, {"service_time", {{"type", "exponential"}, {"mean", 0.001}}}};
    auto n = makeQueue(node);
    json degraded = {{"type", "pattern"}, {"pattern", "degraded_capacity"}, {"factor", 0.5}};
    ASSERT_TRUE(n->reconfigure(degraded, node, 0.0, true));
    EXPECT_EQ(degraded.at("_nominal").at("service_rate_factor"), 1.0);
    json flood = {{"type", "pattern"}, {"pattern", "flood"}, {"duration", 10}};
    EXPECT_TRUE(n->reconfigure(flood, degraded, 0.0, true));
    // An element without a queue: the registry is asked, and says what is missing
    try {
        DelayFunctionRegistry::get().create(json{{"type", "pattern"}, {"pattern", "ddos"}}, FunctionContext{1, 0.0});
        FAIL() << "accepted";
    } catch (const std::invalid_argument& e) {
        EXPECT_NE(std::string(e.what()).find("needs an element with a \"queue\" delay function"), std::string::npos) << e.what();
    }
}

TEST(QueuePattern, DumpAndRestoreDuringAFloodContinuesIdentically) {
    const json description = {{"type", "queue"}, {"service_time", {{"type", "exponential"}, {"mean", 0.01}}}, {"max_backlog_seconds", 1.0}};
    auto q = makeQueue(description, 5);
    json pattern = {{"type", "pattern"}, {"pattern", "ddos"}, {"intensity", 1.3}, {"ramp", 2}, {"duration", 20}};
    for (int i = 0; i < 500; i++) delayAt(*q, i * 0.02);
    ASSERT_TRUE(q->reconfigure(pattern, description, 10.0, true));
    for (int i = 500; i < 800; i++) delayAt(*q, i * 0.02);
    std::shared_ptr<DelayFunction> base = q;
    auto restored = loadFromString<std::shared_ptr<DelayFunction>>(saveToString(base));
    for (int i = 800; i < 3000; i++) {
        TestInfo x(i * 0.02), y(i * 0.02);
        ASSERT_EQ(q->applyWithLoss(x), restored->applyWithLoss(y)) << i;
        ASSERT_EQ(x.time_received, y.time_received) << i;
    }
    EXPECT_GT(q->dropped(), 0u);
}

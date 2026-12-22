/*
Copyright (c) 2026, RTE (https://www.rte-france.com)
See AUTHORS.md
SPDX-License-Identifier: MPL-2.0
This file is part of Twin-CR, a platform for real-time cyber-physical
co-simulation of power systems.
*/

// Tests of the integrity contingency "forged_messages" (ForgedMessages.h): messages injected at a node of a network,
// which cross the elements of their path from that node on, under the event loop of the orchestrator. The registry,
// the models and the core library are linked in.

#include "CommunicationElements.h"
#include "CommunicationLinks.h"
#include "ForgedMessages.h"
#include "FunctionRegistry.h"
#include "Information.h"
#include "IntegrityRecord.h"
#include "NetworkGraph.h"
#include "Orchestrator.h"
#include "Tase2.h"

#include <gtest/gtest.h>
#include <nlohmann/json.hpp>
#include <ser20/archives/binary.hpp>
#include <toml++/toml.h>
#include <unistd.h>

#include <atomic>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <map>
#include <memory>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

using json = nlohmann::json;
namespace mark = message_mark;

namespace {

void nothing() {}

json pattern(const std::string& name, json parameters = json::object()) {
    json p = {{"type", "pattern"}, {"pattern", name}};
    p.update(parameters);
    return p;
}

json forged(json parameters) {
    json p = pattern("forged_messages", {{"destination", "SCADA"}});
    p.update(parameters);
    return p;
}

const json kDropCheck = {{"type", "integrity_check"}, {"action", "drop"}};

// 10 ms per message, a buffer of 1.005 s of work (100 messages)
json queue(json extra = json::object()) {
    json q = {{"type", "queue"}, {"link_rate_bps", 48000}, {"message_size_bytes", 60}, {"max_backlog_seconds", 1.005}};
    q.update(extra);
    return q;
}

// RTU_1 and RTU_2 send to the SCADA through the gateway GW. The link RTU_1 -> GW is a queue (A), the link
// RTU_2 -> GW delays by 50 ms, the link GW -> SCADA is a queue (B).
json network(json a = queue(), json b = queue()) {
    return {
        {"links",
         {{{"from", "RTU_1"}, {"fromtype", "FIELD_A"}, {"to", "GW"}, {"totype", "GW"}},
          {{"from", "RTU_2"}, {"fromtype", "FIELD_B"}, {"to", "GW"}, {"totype", "GW"}},
          {{"from", "GW"}, {"fromtype", "GW"}, {"to", "SCADA"}, {"totype", "SCADA"}}}},
        {"links_characteristics_by_link_type",
         {{{"fromtype", "FIELD_A"}, {"totype", "GW"}, {"delay_function", a}},
          {{"fromtype", "FIELD_B"}, {"totype", "GW"}, {"delay_function", {{"type", "fixed"}, {"delay", 0.05}}}},
          {{"fromtype", "GW"}, {"totype", "SCADA"}, {"delay_function", b}}}},
    };
}

struct Delivery {
    std::string id;
    std::string topic;
    double value;
    double time_sent;
    double time_received;
    uint8_t mark;
    int validity;  // -1: no TASE.2 data
    bool control;
    int type = -1;  // the TASE.2 signalisation type; -1: no TASE.2 data

    bool operator==(const Delivery&) const = default;
};

// The network above, its messages carried as the information flow model carries them (see test_integrity_check.cpp)
class Forged : public ::testing::Test {
    protected:
        void SetUp() override {
            const auto* test = ::testing::UnitTest::GetInstance()->current_test_info();
            dir_ = std::filesystem::temp_directory_path() / ("ifm_forged_" + std::to_string(getpid()) + "_" + test->name());
            std::filesystem::create_directories(dir_);
            spdlog::set_level(spdlog::level::warn);
            build(network());
        }

        void build(const json& config, std::optional<json> cycosim = std::nullopt) {
            std::ofstream(dir_ / "cyber_config.json") << config.dump();
            start(0.0);
            graph_ = std::make_unique<NetworkGraph>(dir_ / "cyber_config.json", "SCADA", cycosim, 20261222);
            observe();
        }

        void observe() {
            graph_->setMarkedDeliveryObserver([this](const InformationReceived& info, uint8_t m) { delivered_marks_[{info.id, info.time_received}] = m; });
        }

        void TearDown() override {
            graph_.reset();
            std::filesystem::remove_all(dir_);
        }

        void start(double t) {
            Orchestrator::create(dir_, toml::parse("[master]\nperiod = 1e7\nspeedup = 1e9\n"), t, 1e7, "ifm_forged_test");
            Orchestrator::get().subscribe<MeasurementSent>([this](const MeasurementSent& sent) { carry<MeasurementReceived>(sent); });
            Orchestrator::get().subscribe<ControlSent>([this](const ControlSent& sent) { carry<ControlReceived>(sent); });
            Orchestrator::get().subscribe<MeasurementReceived>([this](const MeasurementReceived& m) { record(m, false); });
            Orchestrator::get().subscribe<ControlReceived>([this](const ControlReceived& c) { record(c, true); });
        }

        template <class Received, class Sent>
        void carry(const Sent& sent) {
            Received received(sent, now());
            const bool lost = graph_->propagate<NetworkGraph::From::kStart>(received);
            graph_->pathEnded(received, lost);
            if (lost) return;
            const double time = received.time_received;
            Orchestrator::get().emitLater(std::move(received), time);
        }

        void record(const InformationReceived& info, bool control) {
            uint8_t m = 0;
            if (auto it = delivered_marks_.find({info.id, info.time_received}); it != delivered_marks_.end()) {
                m = it->second;
                delivered_marks_.erase(it);
            }
            delivered_.push_back({info.id, info.topic, info.value.to_double(), info.time_sent, info.time_received, m,
                                  info.tase2_data ? info.tase2_data->validity : -1, control,
                                  info.tase2_data ? static_cast<int>(info.tase2_data->signalisation_type) : -1});
        }

        void at(double t) {
            Orchestrator::get().scheduleEvent(t, makeCallback<&nothing>());
            Orchestrator::get().run(t);
            ASSERT_EQ(Orchestrator::get().getCurrentTime(), t);
        }

        double now() const { return Orchestrator::get().getCurrentTime(); }

        void send(const std::string& rtu, const std::string& id, double value) {
            Orchestrator::get().emit(MeasurementSent(id, Value(value), now(), "SCADA", graph_->getPath(rtu, "SCADA"), rtu, std::nullopt));
        }

        // RTU_1 and RTU_2 each send one measurement every 0.1 s, from 'from' to 'to' (excluded), as times go by
        void traffic(double from, double to) {
            for (int k = 0; from + 0.1 * k < to - 1e-9; k++) {
                at(from + 0.1 * k);
                send("RTU_1", "R1_" + std::to_string(k), k);
                send("RTU_2", "R2_" + std::to_string(k), k);
            }
        }

        void linkCommand(const std::string& from, const std::string& to, const json& characteristics) {
            graph_->addCharacteristicsToLink(from, to, characteristics, Mode::Validate);
            graph_->addCharacteristicsToLink(from, to, characteristics, Mode::Execute);
        }

        void nodeCommand(const std::string& name, const json& characteristics) {
            graph_->addCharacteristicsToNode(name, characteristics, Mode::Validate);
            graph_->addCharacteristicsToNode(name, characteristics, Mode::Execute);
        }

        void inject(const std::string& name, const json& contingency) { nodeCommand(name, {{"corruption_functions", json::array({contingency})}}); }

        // The refusal of a command on a node, as the command check gives it; "" when it is accepted
        std::string nodeRefusal(const std::string& name, const json& contingency) {
            try {
                graph_->addCharacteristicsToNode(name, {{"corruption_functions", json::array({contingency})}}, Mode::Validate);
            } catch (const std::exception& e) {
                return e.what();
            }
            return "";
        }

        std::string linkRefusal(const std::string& from, const std::string& to, const json& contingency) {
            try {
                graph_->addCharacteristicsToLink(from, to, {{"corruption_functions", json::array({contingency})}}, Mode::Validate);
            } catch (const std::exception& e) {
                return e.what();
            }
            return "";
        }

        json contingencies(const std::string& name) { return graph_->getNodeState(name).value("integrity_contingencies", json::array()); }
        json contingency(const std::string& name, size_t i = 0) { return contingencies(name).at(i); }
        json linkState(const std::string& from, const std::string& to) { return graph_->getLinkState(from, to); }
        uint64_t served(const std::string& from, const std::string& to) { return linkState(from, to).at("delay_function").at("served").get<uint64_t>(); }

        std::string dump() {
            std::ostringstream os(std::ios::binary);
            {
                ser20::BinaryOutputArchive ar(os);
                ar(*graph_);
            }
            return os.str();
        }

        void restore(const std::string& data, double t) {
            start(t);
            graph_ = std::make_unique<NetworkGraph>();
            std::istringstream is(data, std::ios::binary);
            ser20::BinaryInputArchive ar(is);
            ar(*graph_);
            observe();
        }

        std::vector<Delivery> received() {
            std::vector<Delivery> all = std::move(delivered_);
            delivered_.clear();
            return all;
        }

        static std::vector<Delivery> from(const std::vector<Delivery>& all, const std::string& prefix) {
            std::vector<Delivery> some;
            for (const auto& d : all)
                if (d.id.rfind(prefix, 0) == 0) some.push_back(d);
            return some;
        }

        std::filesystem::path dir_;
        std::unique_ptr<NetworkGraph> graph_;
        std::map<std::pair<std::string, double>, uint8_t> delivered_marks_;
        std::vector<Delivery> delivered_;
};

uint64_t counter(const json& state, const std::string& key) { return state.at(key).get<uint64_t>(); }

void PrintTo(const Delivery& d, std::ostream* os) {
    *os << d.id << " sent " << d.time_sent << " received " << d.time_received << " mark " << static_cast<int>(d.mark);
}

}  // namespace

// --- The description ------------------------------------------------------------------------------------------------

TEST_F(Forged, TheDescriptionIsCheckedWhenTheCommandIsChecked) {
    const auto refused = [this](const json& contingency, const std::string& part) {
        const std::string refusal = nodeRefusal("RTU_1", contingency);
        EXPECT_NE(refusal.find(part), std::string::npos) << contingency.dump() << " -> " << refusal;
    };
    EXPECT_EQ(nodeRefusal("RTU_1", forged({{"rate", 100}})), "");
    EXPECT_EQ(nodeRefusal("RTU_1", forged({{"rate", ifm::ForgedMessages::kMaxRate}, {"credibility", "credible"}, {"delay", 1}, {"duration", 2}})), "");
    refused(pattern("forged_messages", {{"rate", 100}}), "give 'destination'");
    refused(forged({{"destination", "NOWHERE"}, {"rate", 100}}), "NOWHERE");
    refused(forged({{"destination", "RTU_1"}, {"rate", 100}}), "itself");
    refused(forged({{"destination", 3}, {"rate", 100}}), "'destination' must be the name of a node");
    refused(forged(json::object()), "give 'rate'");
    refused(forged({{"rate", 0}}), "'rate' must be");
    refused(forged({{"rate", -1}}), "'rate' must be");
    refused(forged({{"rate", ifm::ForgedMessages::kMaxRate + 1}}), "ddos");
    refused(forged({{"rate", "fast"}}), "'rate' must be");
    refused(forged({{"rate", 100}, {"credibility", "maybe"}}), "'credibility'");
    refused(forged({{"rate", 100}, {"plausibility", {{"rel_tolerance", 0.1}}}}), "unknown parameter 'plausibility'");
    refused(forged({{"rate", 100}, {"signals", {"A"}}}), "unknown parameter 'signals'");
    refused(forged({{"rate", 100}, {"duration", 0}}), "'duration' must be positive");
    refused(forged({{"rate", 100}, {"messages", json::array()}}), "'messages'");
    refused(forged({{"rate", 100}, {"messages", "A"}}), "'messages'");
    refused(forged({{"rate", 100}, {"messages", {{{"topic", "t"}, {"value", 1}}}}}), "'id'");
    refused(forged({{"rate", 100}, {"messages", {{{"id", "A"}, {"value", 1}}}}}), "'topic'");
    refused(forged({{"rate", 100}, {"messages", {{{"id", "A"}, {"topic", "t"}}}}}), "'value'");
    refused(forged({{"rate", 100}, {"messages", {{{"id", "A"}, {"topic", "t"}, {"value", "high"}}}}}), "'value'");
    refused(forged({{"rate", 100}, {"messages", {{{"id", "A"}, {"topic", "t"}, {"value", 1}, {"kind", "state"}}}}}), "'kind'");
    refused(forged({{"rate", 100}, {"messages", {{{"id", "A"}, {"topic", "t"}, {"value", 1}, {"validity", "bad"}}}}}), "'validity'");
    refused(forged({{"rate", 100}, {"messages", {{{"id", "A"}, {"topic", "t"}, {"value", 1}, {"colour", "red"}}}}}), "unknown key 'colour'");
    refused(forged({{"rate", 100}, {"messages", {{{"id", std::string(128, 'x')}, {"topic", "t"}, {"value", 1}}}}}), "127");
    refused(forged({{"rate", 100}, {"messages", {{{"id", ifm::ForgedMessages::kFillerId}, {"topic", "t"}, {"value", 1}}}}}), "filler");
    refused(forged({{"rate", 100}, {"messages", json::array({{{"id", "A"}, {"topic", "t"}, {"value", 1}}})}, {"duration", -1}}), "'duration' must be positive");
    json many = json::array();
    for (size_t i = 0; i <= ifm::ForgedMessages::kMaxListed; i++) many.push_back({{"id", "A"}, {"topic", "t"}, {"value", 1}});
    refused(forged({{"rate", 100}, {"messages", many}}), "1 to 1000 messages");
    many.erase(many.begin());
    EXPECT_EQ(nodeRefusal("RTU_1", forged({{"rate", 100}, {"messages", many}})), "");
    // On a link: the messages leave from a node
    const std::string on_link = linkRefusal("RTU_1", "GW", forged({{"rate", 100}}));
    EXPECT_NE(on_link.find("node"), std::string::npos) << on_link;
    // The refused command changes nothing
    EXPECT_TRUE(contingencies("RTU_1").empty());
}

// A node that forwards its messages to a co-simulated network is outside the model: a path through it is refused
TEST_F(Forged, APathThroughACoSimulatedNodeIsRefused) {
    build(network(), json{{"cycosim_nodes", {"GW"}}});
    const std::string refusal = nodeRefusal("RTU_1", forged({{"rate", 100}}));
    EXPECT_NE(refusal.find("GW"), std::string::npos) << refusal;
    EXPECT_NE(refusal.find("co-simulated"), std::string::npos) << refusal;
}

// --- How many messages, and when ------------------------------------------------------------------------------------

// The k-th message is sent at from + k / rate while it is before the end of the window: rate x duration messages
TEST_F(Forged, RateTimesDurationMessagesAreSentAtFromPlusKOverRate) {
    struct Case {
        double rate, delay, duration;
        uint64_t expected;
    };
    // The end of the window is not in it: with 4 per second for 1 s, the message due at its end (exactly) is not sent
    for (const Case c : {Case{1, 0.25, 3.5, 4}, Case{7.5, 0.1, 2, 15}, Case{2000, 0, 0.5, 1000}, Case{4, 0, 1, 4}}) {
        SCOPED_TRACE(c.rate);
        build(network(queue({{"max_backlog_seconds", 100.0}}), queue({{"max_backlog_seconds", 100.0}})));
        // A check that counts what crosses the node where the messages start
        nodeCommand("RTU_1", {{"corruption_functions", json::array({{{"type", "integrity_check"}, {"action", "count"}}})}});
        at(10.0);
        inject("RTU_1", forged({{"rate", c.rate}, {"delay", c.delay}, {"duration", c.duration}, {"credibility", "credible"},
                                {"messages", {{{"id", "F"}, {"topic", "substation_1"}, {"value", 1.5}}}}}));
        at(10.0 + c.delay + c.duration + 30.0);
        const auto got = received();
        ASSERT_EQ(got.size(), c.expected);
        const double from = 10.0 + c.delay;
        for (size_t k = 0; k < got.size(); k++) {
            EXPECT_EQ(got[k].time_sent, from + static_cast<double>(k) / c.rate) << k;  // exact: the same expression
            EXPECT_EQ(got[k].id, "F");
            EXPECT_EQ(got[k].mark, mark::kForged);
        }
        const json check = graph_->getNodeState("RTU_1").at("corruption_functions").at(0);
        EXPECT_EQ(counter(check, "verified"), c.expected);
        EXPECT_TRUE(contingencies("RTU_1").empty());  // over: removed at its end
    }
}

// The window does not hold its end: the message due exactly then is not sent, even before the end removes the
// contingency (the end and the message at the same time, in either order)
TEST(ForgedWindow, TheMessageDueAtTheEndOfTheWindowIsNotSent) {
    const ifm::FunctionContext context{1, 10.0};
    const auto messages = ifm::ForgedMessages::fromJson(forged({{"rate", 4}, {"duration", 1.0}}), context);
    ifm::MessageInjection::Message message;
    for (int k = 0; k < 4; k++) {
        EXPECT_EQ(messages->nextEmission(), 10.0 + k / 4.0) << k;
        messages->take(message);
    }
    EXPECT_TRUE(std::isinf(messages->nextEmission()));
}

// --- Non-credible messages and a check ------------------------------------------------------------------------------

// Non-credible filler messages from RTU_1, rejected by the check of GW: the queue before the check carries them, the
// elements after it see nothing of them, bit for bit, and the messages of RTU_2 are those of a run without them
TEST_F(Forged, NonCredibleMessagesLoadTheElementsBeforeTheCheckAndNothingAfterIt) {
    std::vector<Delivery> runs[2];
    uint64_t served_a[2], served_b[2];
    for (int injected = 0; injected < 2; injected++) {
        build(network());
        nodeCommand("GW", {{"corruption_functions", json::array({kDropCheck})}});
        at(1.0);
        if (injected) inject("RTU_1", forged({{"rate", 50}, {"delay", 1.0}, {"duration", 2.0}}));
        traffic(1.0, 6.0);
        at(20.0);
        if (injected) {
            const json state = contingencies("RTU_1");
            EXPECT_TRUE(state.empty());  // over
        }
        runs[injected] = received();
        served_a[injected] = served("RTU_1", "GW");
        served_b[injected] = served("GW", "SCADA");
        EXPECT_EQ(graph_->integrityRecord(), nullptr);  // filler messages are never recorded
    }
    EXPECT_EQ(served_a[1], served_a[0] + 100);
    EXPECT_EQ(served_b[1], served_b[0]);
    EXPECT_EQ(from(runs[1], "R2_"), from(runs[0], "R2_"));
    EXPECT_EQ(from(runs[1], "R2_").size(), 50u);
    EXPECT_EQ(from(runs[1], "R1_").size(), 50u);  // all delivered, some later: they wait behind the forged ones in A
    double late = 0;
    for (size_t k = 0; k < 50; k++) late += from(runs[1], "R1_")[k].time_received - from(runs[0], "R1_")[k].time_received;
    EXPECT_GT(late, 0.0);
    EXPECT_EQ(runs[1].size(), 100u);                // no filler message delivered
    for (const auto& d : runs[1]) EXPECT_EQ(d.mark, 0) << d.id;
}

// The counters of the contingency while it is on the node: the filler messages rejected by the check
TEST_F(Forged, TheStateCountsTheMessagesSentAndWhatBecameOfThem) {
    nodeCommand("GW", {{"corruption_functions", json::array({kDropCheck})}});
    at(1.0);
    inject("RTU_1", forged({{"rate", 50}, {"duration", 10.0}}));
    at(3.0);
    const json s = contingency("RTU_1");
    EXPECT_EQ(s.at("pattern"), "forged_messages");
    EXPECT_EQ(s.at("type"), "forged_messages");
    EXPECT_EQ(s.at("destination"), "SCADA");
    EXPECT_EQ(s.at("credibility"), "non_credible");
    EXPECT_DOUBLE_EQ(s.at("rate").get<double>(), 50.0);
    EXPECT_DOUBLE_EQ(s.at("from").get<double>(), 1.0);
    EXPECT_DOUBLE_EQ(s.at("to").get<double>(), 11.0);
    EXPECT_EQ(s.at("messages"), 0);
    EXPECT_EQ(counter(s, "sent"), 101u);  // 1.0, 1.02, ..., 3.0
    // The model applies the whole path of a message when it is sent: the check has rejected them all
    EXPECT_EQ(counter(s, "rejected"), 101u);
    EXPECT_EQ(counter(s, "reached_destination"), 0u);
    EXPECT_EQ(counter(s, "lost"), 0u);
    at(3.5);
    EXPECT_EQ(counter(contingency("RTU_1"), "rejected"), 126u);
    const json check = graph_->getNodeState("GW").at("corruption_functions").at(0);
    EXPECT_EQ(counter(check, "rejected"), 126u);
}

// Without a check the filler messages reach the destination and are discarded there: the elements after GW carry them
TEST_F(Forged, WithoutACheckFillerMessagesReachTheDestinationAndAreDiscarded) {
    at(1.0);
    inject("RTU_1", forged({{"rate", 50}, {"duration", 2.0}}));
    at(2.0);
    const json s = contingency("RTU_1");
    EXPECT_EQ(counter(s, "reached_destination"), 51u);  // 1.0, 1.02, ..., 2.0
    at(10.0);
    EXPECT_TRUE(received().empty());
    EXPECT_EQ(served("RTU_1", "GW"), 100u);
    EXPECT_EQ(served("GW", "SCADA"), 100u);
    EXPECT_EQ(graph_->integrityRecord(), nullptr);
}

// The messages of the list are delivered as a message of their topic is, value and validity as written, with the
// mark of forged messages, and counted in the integrity record
TEST_F(Forged, ListedMessagesAreDeliveredWithTheirValueAndRecorded) {
    at(1.0);
    inject("RTU_1", forged({{"rate", 4}, {"duration", 1.0},
                            {"messages",
                             {{{"id", "B1_U"}, {"topic", "substation_1"}, {"value", 230.5}, {"validity", "questionable"}},
                              {{"id", "B1_breaker"}, {"topic", "substation_1"}, {"value", true}},
                              {{"id", "OPEN_1"}, {"topic", "HMI"}, {"value", 1}, {"kind", "control"}, {"validity", "good"}}}}}));
    at(5.0);
    const auto got = received();
    ASSERT_EQ(got.size(), 4u);
    EXPECT_EQ(got[0], (Delivery{"B1_U", "substation_1", 230.5, 1.0, got[0].time_received, mark::kForged | mark::kNonCredible,
                                tase2::QUALITY_VALIDITY_QUESTIONABLE, false, static_cast<int>(tase2::SignalisationType::TM)}));
    EXPECT_EQ(got[1].id, "B1_breaker");
    EXPECT_EQ(got[1].value, 1.0);
    EXPECT_EQ(got[1].validity, -1);
    EXPECT_EQ(got[2].id, "OPEN_1");
    EXPECT_TRUE(got[2].control);
    EXPECT_EQ(got[2].validity, tase2::QUALITY_VALIDITY_GOOD);
    EXPECT_EQ(got[2].type, static_cast<int>(tase2::SignalisationType::TC));
    EXPECT_EQ(got[3].id, "B1_U");  // in turn
    EXPECT_DOUBLE_EQ(got[3].time_sent, 1.75);
    const json record = graph_->integrityRecord()->reply(now(), {}, std::nullopt, std::nullopt, 100);
    // Columns: second, rejected, flagged, delivered, lost_in_reset, forged_rejected, forged_delivered
    EXPECT_NE(record.dump().find("substation_1"), std::string::npos) << record.dump();
    uint64_t forged_delivered = 0, delivered = 0;
    for (const auto& source : record.at("sources"))
        for (const auto& row : source.at("seconds")) {
            forged_delivered += row.at(6).get<uint64_t>();
            delivered += row.at(3).get<uint64_t>();
        }
    EXPECT_EQ(forged_delivered, 4u) << record.dump();
    EXPECT_EQ(delivered, 0u) << record.dump();  // not a message of the source: counted as forged only
    EXPECT_TRUE(contingencies("RTU_1").empty());  // over
}

// A credible forged message passes a check: the check verifies the protection, which it has
TEST_F(Forged, CredibleMessagesPassTheCheck) {
    nodeCommand("GW", {{"corruption_functions", json::array({kDropCheck})}});
    at(1.0);
    inject("RTU_1", forged({{"rate", 10}, {"duration", 1.0}, {"credibility", "credible"},
                            {"messages", {{{"id", "B1_U"}, {"topic", "substation_1"}, {"value", 1.0}}}}}));
    at(1.95);
    EXPECT_EQ(counter(contingency("RTU_1"), "reached_destination"), 10u);
    EXPECT_EQ(counter(contingency("RTU_1"), "rejected"), 0u);
    const auto got = received();
    ASSERT_EQ(got.size(), 10u);
    for (const auto& d : got) EXPECT_EQ(d.mark, mark::kForged);
    // [second, rejected, flagged, delivered, lost_in_reset, forged_rejected, forged_delivered]: forged, not non-credible
    const json record = graph_->integrityRecord()->reply(now(), {"substation_1"}, std::nullopt, std::nullopt, 100);
    EXPECT_EQ(record.at("sources").at(0).at("seconds"), json::parse("[[1, 0, 0, 0, 0, 0, 10]]"));
}

// A small buffer before the check: the forged messages fill it, valid messages that cross it are lost there; after the
// check nothing changes
TEST_F(Forged, BeforeTheCheckValidMessagesAreLostInAFullBufferAfterItNothingChanges) {
    std::vector<Delivery> runs[2];
    for (int injected = 0; injected < 2; injected++) {
        build(network(queue({{"max_backlog_seconds", 0.1}})));
        nodeCommand("GW", {{"corruption_functions", json::array({kDropCheck})}});
        at(1.0);
        if (injected) inject("RTU_1", forged({{"rate", 2000}, {"delay", 1.0}, {"duration", 1.0}}));
        traffic(1.0, 4.0);
        at(10.0);
        runs[injected] = received();
    }
    EXPECT_EQ(from(runs[1], "R2_"), from(runs[0], "R2_"));
    EXPECT_EQ(from(runs[0], "R1_").size(), 30u);
    EXPECT_LT(from(runs[1], "R1_").size(), 30u);  // lost in the buffer of A during the window
    EXPECT_GE(from(runs[1], "R1_").size(), 20u);  // those sent outside the window
}

TEST_F(Forged, TheMessagesLostInAFullBufferAreCountedLost) {
    build(network(queue({{"max_backlog_seconds", 0.1}})));
    nodeCommand("GW", {{"corruption_functions", json::array({kDropCheck})}});
    at(1.0);
    inject("RTU_1", forged({{"rate", 2000}, {"duration", 1.0}}));
    at(1.999);
    const json s = contingency("RTU_1");
    EXPECT_EQ(counter(s, "sent"), 1999u);  // 1.0, 1.0005, ..., 1.999
    EXPECT_GT(counter(s, "lost"), 1800u);  // the queue A serves 100 messages per second
    EXPECT_GT(counter(s, "rejected"), 100u);
    EXPECT_EQ(counter(s, "lost") + counter(s, "rejected"), 1999u);
}

// --- Queues in their steady state -----------------------------------------------------------------------------------

// A queue in its steady state on the path is simulated message by message while forged messages cross it, then goes
// back to its steady state once what they left has drained
TEST_F(Forged, QueuesInTheirSteadyStateAreSimulatedWhileTheMessagesCrossThem) {
    const json steady = queue({{"offered_messages_per_second", 20}});
    build(network(steady, steady));
    const auto mode = [this](const std::string& from, const std::string& to) { return linkState(from, to).at("delay_function").at("mode").get<std::string>(); };
    traffic(1.0, 3.0);
    at(3.0);
    EXPECT_EQ(mode("RTU_1", "GW"), "steady_state");
    EXPECT_EQ(mode("GW", "SCADA"), "steady_state");
    inject("RTU_1", forged({{"rate", 50}, {"duration", 2.0}}));
    traffic(3.0, 5.0);
    at(5.0);
    EXPECT_EQ(mode("RTU_1", "GW"), "simulated");
    EXPECT_EQ(mode("GW", "SCADA"), "simulated");
    // The last forged message is sent at 4.98 and reaches each queue about 10 ms later: simulated until about 6.0, then
    // until what is left has drained
    traffic(5.0, 5.9);
    at(5.9);
    EXPECT_EQ(mode("RTU_1", "GW"), "simulated");
    EXPECT_EQ(mode("GW", "SCADA"), "simulated");
    traffic(6.0, 7.0);
    at(7.0);
    EXPECT_EQ(mode("RTU_1", "GW"), "steady_state");
    EXPECT_EQ(mode("GW", "SCADA"), "steady_state");
}

namespace {
double meanDelay(const std::vector<Delivery>& all) {
    double sum = 0.0;
    for (const auto& d : all) sum += d.time_received - d.time_sent;
    return all.empty() ? 0.0 : sum / static_cast<double>(all.size());
}
}  // namespace

// The genuine messages of RTU_2 cross the queue B with forged messages of RTU_1 that reach it through 'a': B in its
// steady state, and B always simulated (no load declared), which is what the steady state stands for
TEST_F(Forged, AQueueReachedLongAfterTheSendingSeesTheMessagesAsAQueueAlwaysSimulated) {
    for (double upstream : {0.5, 0.95, 1.05, 2.0}) {
        double mean[2];
        for (int steady = 0; steady < 2; steady++) {
            json b = queue({{"max_backlog_seconds", 50.0}});
            if (steady) b["offered_messages_per_second"] = 20;
            build(network({{"type", "fixed"}, {"delay", upstream}}, b));
            at(1.0);
            inject("RTU_1", forged({{"rate", 95}, {"duration", 3.0}}));
            traffic(1.0, 6.0);
            at(60.0);
            const auto r2 = from(received(), "R2_");
            ASSERT_EQ(r2.size(), 50u);
            mean[steady] = meanDelay(r2);
        }
        SCOPED_TRACE("upstream delay " + std::to_string(upstream));
        EXPECT_GT(mean[0], 0.4);  // the forged messages load B
        EXPECT_NEAR(mean[1], mean[0], 0.05 * mean[0]);
    }
}

// The same after a queue that the forged messages flood: they leave it up to two seconds after they are sent
TEST_F(Forged, AQueueAfterAFloodedQueueSeesTheMessagesAsAQueueAlwaysSimulated) {
    double mean[2];
    for (int steady = 0; steady < 2; steady++) {
        json b = queue({{"max_backlog_seconds", 50.0}});
        if (steady) b["offered_messages_per_second"] = 20;
        build(network(queue({{"max_backlog_seconds", 5.0}}), b));
        at(1.0);
        inject("RTU_1", forged({{"rate", 150}, {"duration", 4.0}}));
        traffic(1.0, 8.0);
        at(60.0);
        const auto r2 = from(received(), "R2_");
        ASSERT_EQ(r2.size(), 70u);
        mean[steady] = meanDelay(r2);
    }
    EXPECT_GT(mean[0], 0.4);
    EXPECT_NEAR(mean[1], mean[0], 0.05 * mean[0]);
}

// Only the delay function that a forged message enters leaves its steady state: not that of a failed link, which
// loses it before its queue
TEST_F(Forged, TheQueueOfAFailedLinkKeepsItsSteadyState) {
    std::vector<Delivery> runs[2];
    std::string modes[2];
    for (int injected = 0; injected < 2; injected++) {
        const json steady = queue({{"offered_messages_per_second", 20}});
        build(network(steady, steady));
        at(1.0);
        linkCommand("RTU_1", "GW", {{"drop_function", pattern("failure", {{"duration", 1.5}})}});
        if (injected) inject("RTU_1", forged({{"rate", 50}, {"duration", 1.4}}));
        at(2.0);
        modes[injected] = linkState("RTU_1", "GW").at("delay_function").at("mode").get<std::string>();
        traffic(2.5, 6.0);
        at(30.0);
        runs[injected] = received();
    }
    EXPECT_EQ(modes[0], "steady_state");
    EXPECT_EQ(modes[1], modes[0]);
    EXPECT_EQ(from(runs[1], "R1_").size(), 35u);
    EXPECT_EQ(from(runs[1], "R1_"), from(runs[0], "R1_"));
}

// Nor that of the backup while the primary carries
TEST_F(Forged, TheBackupKeepsItsSteadyStateWhileThePrimaryCarries) {
    const json steady = queue({{"offered_messages_per_second", 20}});
    build(network(queue(), steady));
    at(1.0);
    linkCommand("GW", "SCADA", {{"backup", {{"switchover", 0}, {"delay_function", steady}}}});
    inject("RTU_1", forged({{"rate", 50}, {"duration", 0.5}}));
    at(1.6);
    const json link = linkState("GW", "SCADA");
    EXPECT_EQ(link.at("delay_function").at("mode"), "simulated");
    EXPECT_EQ(link.at("backup").at("delay_function").at("mode"), "steady_state");
}

// Nor that of the primary while the backup carries
TEST_F(Forged, ThePrimaryKeepsItsSteadyStateWhileTheBackupCarries) {
    const json steady = queue({{"offered_messages_per_second", 20}});
    build(network(queue(), steady));
    at(1.0);
    linkCommand("GW", "SCADA", {{"backup", {{"switchover", 0}, {"delay_function", steady}}}});
    linkCommand("GW", "SCADA", {{"drop_function", pattern("failure", {{"duration", 5.0}})}});
    inject("RTU_1", forged({{"rate", 50}, {"duration", 0.5}}));
    at(1.6);
    const json link = linkState("GW", "SCADA");
    EXPECT_EQ(link.at("backup").at("delay_function").at("mode"), "simulated");
    EXPECT_EQ(link.at("delay_function").at("mode"), "steady_state");
}

// --- The end of the contingency -------------------------------------------------------------------------------------

TEST_F(Forged, AClearEndsTheMessagesAtOnce) {
    for (int by_command = 0; by_command < 2; by_command++) {
        SCOPED_TRACE(by_command);
        build(network());
        at(1.0);
        inject("RTU_1", forged({{"rate", 10}, {"duration", 10.0}, {"credibility", "credible"},
                                {"messages", {{{"id", "F"}, {"topic", "substation_1"}, {"value", 1.0}}}}}));
        at(3.005);  // the message of 3.0 is on its way (10 ms in A, 10 ms in B)
        EXPECT_TRUE(received().size() < 21u);
        if (by_command) graph_->clearContingencies();
        else inject("RTU_1", pattern("clear"));
        EXPECT_TRUE(contingencies("RTU_1").empty());
        at(20.0);
        auto got = received();
        EXPECT_EQ(got.size(), 1u);  // the message of 3.0, which went on
        build(network());  // again, keeping all
        at(1.0);
        inject("RTU_1", forged({{"rate", 10}, {"duration", 10.0}, {"credibility", "credible"},
                                {"messages", {{{"id", "F"}, {"topic", "substation_1"}, {"value", 1.0}}}}}));
        at(3.005);
        if (by_command) graph_->clearContingencies();
        else inject("RTU_1", pattern("clear"));
        at(20.0);
        got = received();
        ASSERT_EQ(got.size(), 21u);  // 1.0, 1.1, ..., 3.0
        EXPECT_EQ(got.back().time_sent, 1.0 + 20.0 / 10.0);
    }
}

// A dump during the window, read back: the same messages are sent, at the same times, with the same counters
TEST_F(Forged, ADumpDuringTheWindowKeepsSendingTheSameMessages) {
    std::vector<Delivery> runs[2];
    json states[2];
    for (int dumped = 0; dumped < 2; dumped++) {
        build(network(queue({{"offered_messages_per_second", 20}}), queue({{"max_backlog_seconds", 0.2}, {"offered_messages_per_second", 20}})));
        nodeCommand("GW", {{"corruption_functions", json::array({{{"type", "integrity_check"}, {"action", "count"}}})}});
        at(1.0);
        inject("RTU_1", forged({{"rate", 40}, {"duration", 3.0},
                                {"messages", {{{"id", "F1"}, {"topic", "substation_1"}, {"value", 1.0}},
                                              {{"id", "F2"}, {"topic", "substation_1"}, {"value", 2.0}}}}}));
        inject("RTU_2", forged({{"rate", 70}, {"duration", 3.0}}));  // with the others, more than the queue B serves
        traffic(1.0, 2.5);
        at(2.5);
        received();  // what is on its way at the dump is delivered by the event loop that the dump leaves behind
        if (dumped) restore(dump(), 2.5);
        traffic(2.5, 3.5);
        at(3.5);
        states[dumped] = {contingency("RTU_1"), contingency("RTU_2")};
        at(10.0);
        for (auto& d : received())
            if (d.time_sent > 2.5) runs[dumped].push_back(d);
    }
    EXPECT_EQ(runs[1], runs[0]);
    EXPECT_GT(from(runs[0], "F").size(), 10u);
    EXPECT_EQ(states[1], states[0]);
    EXPECT_GT(counter(states[0][0], "lost"), 0u);  // in the full buffer of B
}

// --- Two contingencies, a failed element, a backup, a held message ---------------------------------------------------

TEST_F(Forged, TwoContingenciesOnOneNodeSendTheirOwnMessages) {
    at(1.0);
    inject("RTU_1", forged({{"rate", 2}, {"duration", 2.0}, {"credibility", "credible"}, {"messages", {{{"id", "A"}, {"topic", "t"}, {"value", 1.0}}}}}));
    inject("RTU_1", forged({{"rate", 3}, {"duration", 2.0}, {"credibility", "credible"}, {"messages", {{{"id", "B"}, {"topic", "t"}, {"value", 2.0}}}}}));
    at(2.9);
    ASSERT_EQ(contingencies("RTU_1").size(), 2u);
    EXPECT_EQ(counter(contingency("RTU_1", 0), "reached_destination"), 4u);
    EXPECT_EQ(counter(contingency("RTU_1", 1), "reached_destination"), 6u);
    const auto got = received();
    EXPECT_EQ(from(got, "A").size(), 4u);
    EXPECT_EQ(from(got, "B").size(), 6u);
    // At 1.0 and 2.0 both send: in the order of the list
    EXPECT_EQ(got[0].id, "A");
    EXPECT_EQ(got[1].id, "B");
}

TEST_F(Forged, MessagesOnAPathThroughAFailedElementAreLost) {
    at(1.0);
    linkCommand("GW", "SCADA", {{"drop_function", pattern("failure", {{"duration", 5.0}})}});
    inject("RTU_1", forged({{"rate", 10}, {"duration", 2.0}}));
    at(2.95);
    EXPECT_EQ(counter(contingency("RTU_1"), "lost"), 20u);
    EXPECT_EQ(counter(contingency("RTU_1"), "reached_destination"), 0u);
}

TEST_F(Forged, MessagesOnAPathWithABackupGoThroughTheBackup) {
    at(1.0);
    linkCommand("GW", "SCADA", {{"backup", {{"switchover", 0}, {"delay_function", {{"type", "fixed"}, {"delay", 0.5}}}}}});
    linkCommand("GW", "SCADA", {{"drop_function", pattern("failure", {{"duration", 5.0}})}});
    inject("RTU_1", forged({{"rate", 10}, {"duration", 2.0}, {"credibility", "credible"}, {"messages", {{{"id", "F"}, {"topic", "t"}, {"value", 1.0}}}}}));
    at(2.95);
    // The model applies the whole path of a message when it is sent: counted then
    EXPECT_EQ(counter(contingency("RTU_1"), "reached_destination"), 20u);
    at(4.0);
    const auto got = received();
    ASSERT_EQ(got.size(), 20u);
    EXPECT_NEAR(got[0].time_received - got[0].time_sent, 0.01 + 0.5, 1e-9);  // A, then the backup
}

// A message held by a stalled queue is not counted while it is held, and once when its path ends
TEST_F(Forged, AHeldMessageIsCountedOnceWhenItsPathEnds) {
    at(1.0);
    linkCommand("GW", "SCADA", {{"delay_function", pattern("stall", {{"duration", 2.0}})}});
    inject("RTU_1", forged({{"rate", 10}, {"duration", 4.0}, {"credibility", "credible"}, {"messages", {{{"id", "F"}, {"topic", "t"}, {"value", 1.0}}}}}));
    at(2.55);
    json s = contingency("RTU_1");
    EXPECT_EQ(counter(s, "sent"), 16u);  // 1.0, 1.1, ..., 2.5
    EXPECT_EQ(counter(s, "reached_destination") + counter(s, "lost") + counter(s, "rejected"), 0u);
    EXPECT_EQ(linkState("GW", "SCADA").value("held_messages", 0), 16);
    // Released at 3.0, through a dump while held
    restore(dump(), 2.55);
    at(4.55);
    s = contingency("RTU_1");
    EXPECT_EQ(counter(s, "sent"), 36u);
    EXPECT_EQ(counter(s, "lost") + counter(s, "rejected"), 0u);
    EXPECT_EQ(counter(s, "reached_destination"), 36u);
    EXPECT_EQ(received().size(), 36u);
}

// A node that publishes the messages that cross it (intermediary information) never publishes a filler message, held
// on the way or not. The broker is not started in this test: a message published would stop it.
TEST_F(Forged, AFillerMessageIsNeverPublishedByANodeOnItsPath) {
    graph_->getNode(graph_->getPath("GW", "GW").front()).setPublishIntermediaryInfo(true);
    at(1.0);
    linkCommand("RTU_1", "GW", {{"delay_function", pattern("stall", {{"duration", 1.0}})}});
    inject("RTU_1", forged({{"rate", 10}, {"duration", 3.0}}));
    at(5.0);
    EXPECT_TRUE(received().empty());
    EXPECT_EQ(served("GW", "SCADA"), 30u);  // through GW: those held by the stall, then the others
    // Held by GW itself, and released there
    nodeCommand("GW", {{"delay_function", queue()}});
    nodeCommand("GW", {{"delay_function", pattern("stall", {{"duration", 1.0}})}});
    inject("RTU_1", forged({{"rate", 10}, {"duration", 0.5}}));
    at(5.45);
    EXPECT_EQ(graph_->getNodeState("GW").value("held_messages", 0), 5);
    at(8.0);
    EXPECT_TRUE(received().empty());
    EXPECT_EQ(served("GW", "SCADA"), 35u);
}

// --- Only the elements that a forged message reaches see it ---------------------------------------------------------

// The check of GW rejects the non-credible messages of RTU_1: the queue GW -> SCADA, in its steady state, after the
// check, never sees them. It keeps its steady state, and the messages of RTU_2 that cross it are those of a run without
// forged messages, bit for bit
TEST_F(Forged, AQueueAfterTheCheckThatRejectsTheMessagesKeepsItsSteadyState) {
    std::vector<Delivery> runs[2];
    std::string modes[2];
    for (int injected = 0; injected < 2; injected++) {
        build(network(queue(), queue({{"offered_messages_per_second", 20}})));
        nodeCommand("GW", {{"corruption_functions", json::array({kDropCheck})}});
        at(1.0);
        if (injected) inject("RTU_1", forged({{"rate", 50}, {"delay", 1.0}, {"duration", 2.0}}));
        traffic(1.0, 2.5);
        at(2.5);
        modes[injected] = linkState("GW", "SCADA").at("delay_function").at("mode").get<std::string>();
        traffic(2.5, 6.0);
        at(20.0);
        runs[injected] = received();
    }
    EXPECT_EQ(modes[0], "steady_state");
    EXPECT_EQ(modes[1], modes[0]);
    EXPECT_EQ(from(runs[1], "R2_").size(), 50u);
    EXPECT_EQ(from(runs[1], "R2_"), from(runs[0], "R2_"));
}

// A failed forging node loses its messages at once: the elements after it see nothing of them
TEST_F(Forged, AFailedForgingNodeLeavesTheRestOfThePathAsItIs) {
    std::vector<Delivery> runs[2];
    for (int injected = 0; injected < 2; injected++) {
        const json steady = queue({{"offered_messages_per_second", 20}});
        build(network(steady, steady));
        at(1.0);
        nodeCommand("RTU_1", {{"drop_function", pattern("failure", {{"duration", 5.0}})}});
        if (injected) inject("RTU_1", forged({{"rate", 50}, {"duration", 2.0}}));
        traffic(1.0, 2.5);
        at(2.5);
        EXPECT_EQ(linkState("RTU_1", "GW").at("delay_function").at("mode"), "steady_state");
        EXPECT_EQ(linkState("GW", "SCADA").at("delay_function").at("mode"), "steady_state");
        if (injected) EXPECT_EQ(counter(contingency("RTU_1"), "lost"), 76u);  // 1.0, 1.02, ..., 2.5
        traffic(2.5, 4.0);
        at(20.0);
        runs[injected] = received();
    }
    EXPECT_EQ(from(runs[1], "R2_").size(), 30u);
    EXPECT_EQ(from(runs[1], "R2_"), from(runs[0], "R2_"));
}

// A forged message held by a stalled link reaches the elements after it when it is released, not before
TEST_F(Forged, AHeldForgedMessageReachesTheElementsAfterItWhenItIsReleased) {
    const json steady = queue({{"offered_messages_per_second", 20}});
    build(network(queue(), steady));
    at(1.0);
    linkCommand("RTU_1", "GW", {{"delay_function", pattern("stall", {{"duration", 2.0}})}});
    inject("RTU_1", forged({{"rate", 10}, {"duration", 0.5}}));
    at(2.5);
    EXPECT_EQ(linkState("RTU_1", "GW").value("held_messages", 0), 5);
    EXPECT_EQ(linkState("GW", "SCADA").at("delay_function").at("mode"), "steady_state");
    at(3.5);  // released at 3.0
    EXPECT_EQ(linkState("GW", "SCADA").at("delay_function").at("mode"), "simulated");
    EXPECT_TRUE(contingencies("RTU_1").empty());  // over at 1.5: removed
}

// --- Each contingency counts its own messages ------------------------------------------------------------------------

// Two filler flows of one node to one destination: each one counts what it sent
TEST_F(Forged, TwoFillerFlowsToOneDestinationCountTheirOwnMessages) {
    at(1.0);
    inject("RTU_1", forged({{"rate", 10}, {"duration", 1.0}}));
    inject("RTU_1", forged({{"rate", 5}, {"duration", 1.0}}));
    at(1.95);
    const json first = contingency("RTU_1", 0), second = contingency("RTU_1", 1);
    EXPECT_EQ(counter(first, "sent"), 10u);
    EXPECT_EQ(counter(first, "reached_destination"), 10u);
    EXPECT_EQ(counter(second, "sent"), 5u);
    EXPECT_EQ(counter(second, "reached_destination"), 5u);
}

// The messages of a contingency that is cleared while an element holds them are counted nowhere when they are
// released: not by a new contingency of the node, which counts its own
TEST_F(Forged, TheHeldMessagesOfAClearedContingencyAreNotCountedByTheNextOne) {
    at(1.0);
    linkCommand("GW", "SCADA", {{"delay_function", pattern("stall", {{"duration", 2.0}})}});
    inject("RTU_1", forged({{"rate", 10}, {"duration", 1.0}}));
    at(1.55);  // 1.0, 1.1, ..., 1.5 held
    inject("RTU_1", pattern("clear"));
    inject("RTU_1", forged({{"rate", 1}, {"duration", 10.0}}));
    at(4.5);  // released at 3.0
    const json s = contingency("RTU_1");
    EXPECT_EQ(counter(s, "sent"), 3u);  // 1.55, 2.55, 3.55
    EXPECT_EQ(counter(s, "reached_destination"), 3u);
    EXPECT_EQ(counter(s, "lost") + counter(s, "rejected"), 0u);
}

// A contingency whose window ends while an element holds its messages: they go on, are delivered, and are counted
// nowhere; a contingency given to the node later counts its own
TEST_F(Forged, TheHeldMessagesOfAnEndedContingencyGoOnAndAreCountedNowhere) {
    at(1.0);
    linkCommand("GW", "SCADA", {{"delay_function", pattern("stall", {{"duration", 3.0}})}});
    inject("RTU_1", forged({{"rate", 10}, {"duration", 1.0}, {"credibility", "credible"}, {"messages", {{{"id", "F"}, {"topic", "t"}, {"value", 1.0}}}}}));
    at(2.5);
    EXPECT_TRUE(contingencies("RTU_1").empty());
    EXPECT_EQ(linkState("GW", "SCADA").value("held_messages", 0), 10);
    inject("RTU_1", forged({{"rate", 1}, {"duration", 10.0}}));
    at(6.0);  // released at 4.0
    EXPECT_EQ(from(received(), "F").size(), 10u);
    const json s = contingency("RTU_1");
    EXPECT_EQ(counter(s, "sent"), 4u);  // 2.5, 3.5, 4.5, 5.5
    EXPECT_EQ(counter(s, "reached_destination"), 4u);
}

// --- The total rate of the forged messages of the model --------------------------------------------------------------

TEST_F(Forged, TheTotalRateOfTheForgedMessagesOfTheModelIsBounded) {
    const auto accepted = [this](const std::string& node, const json& contingency) {
        EXPECT_EQ(nodeRefusal(node, contingency), "") << node << " " << contingency.dump();
        inject(node, contingency);
    };
    at(1.0);
    accepted("RTU_1", forged({{"rate", 15000}, {"duration", 2.0}}));
    accepted("RTU_2", forged({{"rate", 5000}, {"delay", 5.0}, {"duration", 1.0}}));  // scheduled: counted too
    // Exactly the bound over two nodes; one more message per second is refused, and the refusal changes nothing
    std::string refusal = nodeRefusal("GW", forged({{"rate", 0.5}}));
    EXPECT_NE(refusal.find("20000.5"), std::string::npos) << refusal;
    EXPECT_NE(refusal.find("20000 messages per second"), std::string::npos) << refusal;
    EXPECT_NE(refusal.find("ddos"), std::string::npos) << refusal;
    // A clear in the list gives back the room of the contingencies of the node
    EXPECT_EQ(nodeRefusal("RTU_1", forged({{"rate", 1}})).empty(), false);
    accepted("RTU_1", pattern("clear"));
    accepted("RTU_1", forged({{"rate", 15000}, {"duration", 1.0}}));
    {
        std::string r;
        try {
            graph_->addCharacteristicsToNode("RTU_1", {{"corruption_functions", json::array({pattern("clear"), forged({{"rate", 15000}, {"duration", 1.0}})})}}, Mode::Validate);
        } catch (const std::exception& e) {
            r = e.what();
        }
        EXPECT_EQ(r, "");
    }
    // A clear of the network gives back all the room. A list is accepted or refused as a whole
    graph_->clearContingencies();
    const json before = graph_->getNodeState("GW");
    EXPECT_THROW(nodeCommand("GW", {{"corruption_functions", json::array({forged({{"rate", 15000}}), forged({{"rate", 6000}})})}}), std::invalid_argument);
    EXPECT_EQ(graph_->getNodeState("GW"), before);
    accepted("GW", forged({{"rate", 20000}, {"duration", 0.5}}));
    // The end of a window gives it back too
    at(1.6);
    EXPECT_TRUE(contingencies("GW").empty());
    accepted("RTU_1", forged({{"rate", 20000}, {"delay", 1.0}, {"duration", 1.0}}));
    // Read back from a dump: still counted
    restore(dump(), 1.6);
    EXPECT_NE(nodeRefusal("RTU_2", forged({{"rate", 1}})).find("20001"), std::string::npos);
    at(3.7);  // the window of RTU_1 is over at 3.6
    accepted("RTU_2", forged({{"rate", 20000}, {"duration", 0.1}}));
}

// The rates are added exactly: exactly the bound is accepted whatever came and went before, and a refusal gives the sum
TEST_F(Forged, TheBoundIsExactAfterAnySequenceOfCommands) {
    at(1.0);
    inject("RTU_1", forged({{"rate", 2089.276}, {"duration", 100.0}}));
    inject("RTU_2", forged({{"rate", 17910.724}, {"duration", 100.0}}));
    const std::string refusal = nodeRefusal("GW", forged({{"rate", 0.000001}}));
    EXPECT_NE(refusal.find("would total 20000.000001 messages per second"), std::string::npos) << refusal;
    inject("RTU_1", pattern("clear"));
    inject("RTU_2", pattern("clear"));
    EXPECT_EQ(nodeRefusal("GW", forged({{"rate", 20000}, {"duration", 1.0}})), "");
    // 0.1 + 0.2 + 19999.7 is the bound, which a sum of real numbers puts above it
    inject("RTU_1", forged({{"rate", 0.1}, {"duration", 100.0}}));
    inject("RTU_2", forged({{"rate", 0.2}, {"duration", 100.0}}));
    EXPECT_EQ(nodeRefusal("GW", forged({{"rate", 19999.7}, {"duration", 1.0}})), "");
    const std::string above = nodeRefusal("GW", forged({{"rate", 19999.8}, {"duration", 1.0}}));
    EXPECT_NE(above.find("would total 20000.1 messages per second"), std::string::npos) << above;
}

namespace {
NetworkGraph* scheduled_graph = nullptr;
void commandRtu2At2() {
    scheduled_graph->addCharacteristicsToNode("RTU_2", {{"corruption_functions", json::array({forged({{"rate", 20000}, {"duration", 1.0}})})}}, Mode::Execute);
}
}  // namespace

// A window that ends at the instant of a command does not count for it, whatever was scheduled first: the command for
// 2.0 is scheduled before the contingency of RTU_1, whose end is then the event after it
TEST_F(Forged, AWindowThatEndsAtTheInstantOfACommandLeavesItsRoom) {
    scheduled_graph = graph_.get();
    Orchestrator::get().scheduleEvent(2.0, makeCallback<&commandRtu2At2>());
    at(1.0);
    inject("RTU_1", forged({{"rate", 20000}, {"duration", 1.0}}));  // [1, 2)
    at(2.5);
    EXPECT_EQ(contingencies("RTU_2").size(), 1u);
    EXPECT_TRUE(contingencies("RTU_1").empty());
}

// The cyber configuration file is refused beyond the bound, as for any other wrong value of it
TEST_F(Forged, ACyberConfigurationBeyondTheBoundIsRefused) {
    const json beyond = forged({{"rate", 15000}, {"duration", 10.0}});
    json by_node = network();
    by_node["nodes_characteristics"] = {{{"node", "RTU_1"}, {"corruption_functions", json::array({beyond})}},
                                        {{"node", "RTU_2"}, {"corruption_functions", json::array({beyond})}}};
    json by_type = network();
    by_type["nodes_characteristics_by_node_type"] = {{{"type", "FIELD_A"}, {"corruption_functions", json::array({beyond})}},
                                                     {{"type", "FIELD_B"}, {"corruption_functions", json::array({beyond})}}};
    for (const json& config : {by_node, by_type}) {
        std::string refusal;
        try {
            build(config);
        } catch (const std::invalid_argument& e) {
            refusal = e.what();
        }
        EXPECT_NE(refusal.find("would total 30000 messages per second, above the bound of 20000"), std::string::npos) << refusal;
    }
    by_node["nodes_characteristics"][1]["corruption_functions"][0]["rate"] = 5000;
    build(by_node);
    EXPECT_EQ(contingencies("RTU_1").size() + contingencies("RTU_2").size(), 2u);
}

// A command checked for a later time, by which a window is over, counts the contingencies of the model again: a clear
// in its list still gives back the room of its node, alone or in a command for several nodes, and a refusal gives the
// total of that count
TEST_F(Forged, ACommandForALaterTimeCountsItsClearsAndSaysItsTotal) {
    const auto listRefusal = [this](const std::string& node, const json& list) {
        try {
            graph_->addCharacteristicsToNode(node, {{"corruption_functions", list}}, Mode::Validate);
        } catch (const std::exception& e) {
            return std::string(e.what());
        }
        return std::string();
    };
    const auto commandRefusal = [this](const std::vector<std::string>& nodes, const json& list) {
        try {
            graph_->checkInjectedTotal(nodes, list);
        } catch (const std::exception& e) {
            return std::string(e.what());
        }
        return std::string();
    };
    at(1.0);
    inject("RTU_2", forged({{"rate", 10000}, {"duration", 4.0}}));  // [1, 5)
    inject("RTU_1", forged({{"rate", 10000}, {"duration", 100.0}}));
    const NetworkGraph::BoundCheckTime at5(5.0);  // the commands below are for 5.0: RTU_2 is over by then
    // RTU_1 cleared and given the whole bound
    EXPECT_EQ(listRefusal("RTU_1", json::array({pattern("clear"), forged({{"rate", 20000}})})), "");
    // RTU_1 and GW cleared and given half of it each
    const json half = json::array({pattern("clear"), forged({{"rate", 10000}})});
    EXPECT_EQ(listRefusal("RTU_1", half), "");
    EXPECT_EQ(listRefusal("GW", half), "");
    EXPECT_EQ(commandRefusal({"RTU_1", "GW"}, half), "");
    // A refusal gives what is counted at 5.0, without RTU_2: for one node, and for the nodes of a command together
    const std::string one = listRefusal("GW", json::array({forged({{"rate", 10000.5}})}));
    EXPECT_NE(one.find("would total 20000.5 messages per second"), std::string::npos) << one;
    const json quarter = json::array({forged({{"rate", 5000.5}})});
    EXPECT_EQ(listRefusal("GW", quarter), "");
    EXPECT_EQ(listRefusal("RTU_2", quarter), "");
    const std::string together = commandRefusal({"GW", "RTU_2"}, quarter);
    EXPECT_NE(together.find("would total 20001 messages per second"), std::string::npos) << together;
}

// The time a command is checked for is that of the thread that checks it: a command checked on another thread
// meanwhile is checked for its own time
TEST_F(Forged, TheTimeOfACheckIsThatOfItsThread) {
    at(1.0);
    inject("RTU_2", forged({{"rate", 20000}, {"duration", 4.0}}));  // [1, 5)
    const NetworkGraph::BoundCheckTime at5(5.0);
    EXPECT_EQ(nodeRefusal("RTU_1", forged({{"rate", 1}})), "");
    std::string other;
    std::thread([&] { other = nodeRefusal("RTU_1", forged({{"rate", 1}})); }).join();
    EXPECT_NE(other.find("would total 20001 messages per second"), std::string::npos) << other;
}

// The nodes that a forged message reaches see it as the links do: the destination, directly and once a link that held
// the message lets it go, and a node after a node that held it
TEST_F(Forged, TheNodesOfThePathSeeTheMessagesWhereverTheyAreReleased) {
    const json steady = queue({{"offered_messages_per_second", 20}});
    const auto nodeMode = [this](const std::string& node) { return graph_->getNodeState(node).at("delay_function").at("mode").get<std::string>(); };
    json config = network();
    config["nodes_characteristics"] = {{{"node", "SCADA"}, {"delay_function", steady}}};
    // Directly
    build(config);
    at(1.0);
    inject("RTU_1", forged({{"rate", 10}, {"duration", 0.5}}));
    at(1.2);
    EXPECT_EQ(nodeMode("SCADA"), "simulated");
    // Once the link before it lets the messages go
    build(config);
    at(1.0);
    linkCommand("GW", "SCADA", {{"delay_function", pattern("stall", {{"duration", 2.0}})}});
    inject("RTU_1", forged({{"rate", 10}, {"duration", 0.5}}));
    at(2.5);
    EXPECT_EQ(nodeMode("SCADA"), "steady_state");
    at(3.2);  // released at 3.0
    EXPECT_EQ(nodeMode("SCADA"), "simulated");
    // After a node that held them: GW, once RTU_1 lets them go
    config["nodes_characteristics"] = {{{"node", "RTU_1"}, {"delay_function", queue()}}, {{"node", "GW"}, {"delay_function", steady}}};
    build(config);
    at(1.0);
    nodeCommand("RTU_1", {{"delay_function", pattern("stall", {{"duration", 2.0}})}});
    inject("RTU_1", forged({{"rate", 10}, {"duration", 0.5}}));
    at(2.5);
    EXPECT_EQ(nodeMode("GW"), "steady_state");
    at(3.2);
    EXPECT_EQ(nodeMode("GW"), "simulated");
}

// --- Faults the earlier tests did not see ----------------------------------------------------------------------------

// A dump keeps what the contingency is: its credibility and its list
TEST_F(Forged, ADumpKeepsTheCredibilityAndTheListOfTheContingency) {
    nodeCommand("GW", {{"corruption_functions", json::array({kDropCheck})}});
    at(1.0);
    inject("RTU_1", forged({{"rate", 10}, {"duration", 2.0}, {"credibility", "credible"},
                            {"messages", {{{"id", "A"}, {"topic", "t"}, {"value", 1.0}}, {{"id", "B"}, {"topic", "t"}, {"value", 2.0}}}}}));
    at(1.45);
    const json before = contingency("RTU_1");
    EXPECT_EQ(before.at("credibility"), "credible");
    EXPECT_EQ(before.at("messages"), 2);
    received();
    restore(dump(), 1.45);
    EXPECT_EQ(contingency("RTU_1"), before);
    at(2.95);
    const json after = contingency("RTU_1");
    EXPECT_EQ(counter(after, "sent"), 20u);
    EXPECT_EQ(counter(after, "reached_destination"), 20u);  // credible: the check lets them pass
    for (const auto& d : received()) EXPECT_EQ(d.mark, mark::kForged) << d.id;
}

// A queue in its steady state on the backup that carries the path is simulated while the forged messages cross it: the
// messages of RTU_2 wait behind them there
TEST_F(Forged, AQueueInItsSteadyStateOnABackupSeesTheForgedMessages) {
    std::vector<Delivery> runs[2];
    for (int injected = 0; injected < 2; injected++) {
        build(network());
        at(1.0);
        linkCommand("GW", "SCADA", {{"backup", {{"switchover", 0}, {"delay_function", queue({{"offered_messages_per_second", 20}})}}}});
        linkCommand("GW", "SCADA", {{"drop_function", pattern("failure", {{"duration", 10.0}})}});
        if (injected) inject("RTU_1", forged({{"rate", 150}, {"duration", 1.0}}));
        traffic(1.0, 4.0);
        at(20.0);
        runs[injected] = received();
    }
    double delay[2] = {0, 0};
    for (int i = 0; i < 2; i++)
        for (const auto& d : from(runs[i], "R2_")) delay[i] += d.time_received - d.time_sent;
    EXPECT_EQ(from(runs[1], "R2_").size(), 30u);
    EXPECT_GT(delay[1], delay[0] + 1.0);
}

// A check with a session reset: the forged message that the check rejects is counted rejected, those lost while the
// session is reset are counted lost
TEST_F(Forged, TheMessagesLostInTheResetOfASessionAreCountedLost) {
    nodeCommand("GW", {{"corruption_functions", json::array({{{"type", "integrity_check"}, {"action", "drop"}, {"session_reset", 0.35}}})}});
    at(1.0);
    inject("RTU_1", forged({{"rate", 10}, {"duration", 1.0}}));
    at(1.95);
    const json s = contingency("RTU_1");
    EXPECT_EQ(counter(s, "sent"), 10u);
    EXPECT_GT(counter(s, "rejected"), 0u);
    EXPECT_GT(counter(s, "lost"), 0u);
    EXPECT_EQ(counter(s, "rejected") + counter(s, "lost"), 10u);
}

// A held message that the queue loses when it would let it go is counted lost. As in the test of the held messages of
// the queue: the 100 messages of the first contingency reach GW -> SCADA during its stall and are held (1 s of work,
// a buffer of 1.005 s). M, of the second one, reaches it at 3.3, after the stall, while they leave: it waits behind
// them and is held too. At 2.6 the stall is made to end at 4.6: M meets the 100 at once, more than the buffer, and
// the queue loses it when it lets them go
TEST_F(Forged, AHeldMessageThatTheQueueLosesIsCountedLost) {
    linkCommand("RTU_2", "GW", {{"delay_function", {{"type", "fixed"}, {"delay", 0.8}}}});
    at(1.0);
    linkCommand("GW", "SCADA", {{"delay_function", pattern("stall", {{"duration", 2.0}})}});
    inject("RTU_2", forged({{"rate", 100}, {"duration", 1.0}}));
    at(2.5);
    inject("RTU_2", forged({{"rate", 0.1}, {"duration", 100.0}}));  // M, at 2.5
    at(2.55);
    EXPECT_EQ(linkState("GW", "SCADA").value("held_messages", 0), 101);
    at(2.6);
    linkCommand("GW", "SCADA", {{"delay_function", pattern("stall", {{"duration", 2.0}})}});
    at(10.0);
    const json s = contingency("RTU_2", 0);
    EXPECT_EQ(counter(s, "sent"), 1u);
    EXPECT_EQ(counter(s, "lost"), 1u);
    EXPECT_EQ(counter(s, "reached_destination"), 0u);
}

// A forged control held by a stalled link is counted once, when its path ends
TEST_F(Forged, AHeldForgedControlIsCountedOnce) {
    at(1.0);
    linkCommand("GW", "SCADA", {{"delay_function", pattern("stall", {{"duration", 2.0}})}});
    inject("RTU_1", forged({{"rate", 10}, {"duration", 5.0}, {"credibility", "credible"},
                            {"messages", {{{"id", "OPEN"}, {"topic", "t"}, {"value", 1}, {"kind", "control"}}}}}));
    at(2.55);
    json s = contingency("RTU_1");
    EXPECT_EQ(counter(s, "sent"), 16u);
    EXPECT_EQ(counter(s, "reached_destination") + counter(s, "lost") + counter(s, "rejected"), 0u);
    at(4.55);
    s = contingency("RTU_1");
    EXPECT_EQ(counter(s, "lost") + counter(s, "rejected"), 0u);
    EXPECT_EQ(counter(s, "reached_destination"), 36u);
}

// A held message that the check of the element that held it rejects when it leaves is counted rejected
TEST_F(Forged, AHeldMessageRejectedWhenItLeavesIsCountedRejected) {
    at(1.0);
    nodeCommand("GW", {{"delay_function", queue()}, {"corruption_functions", json::array({kDropCheck})}});
    nodeCommand("GW", {{"delay_function", pattern("stall", {{"duration", 1.0}})}});
    inject("RTU_1", forged({{"rate", 10}, {"duration", 0.5}}));
    at(1.45);
    EXPECT_EQ(graph_->getNodeState("GW").value("held_messages", 0), 5);
    at(3.0);
    const json check = graph_->getNodeState("GW").at("corruption_functions").at(0);
    EXPECT_EQ(counter(check, "rejected"), 5u);
    EXPECT_TRUE(contingencies("RTU_1").empty());  // over: the counts are read from a contingency in force below
    inject("RTU_1", forged({{"rate", 10}, {"duration", 5.0}}));
    nodeCommand("GW", {{"delay_function", pattern("stall", {{"duration", 1.0}})}});
    at(3.45);
    at(4.5);
    const json s = contingency("RTU_1");
    EXPECT_EQ(counter(s, "sent"), 16u);  // 3.0, ..., 4.5
    EXPECT_EQ(counter(s, "rejected"), 16u);
    EXPECT_EQ(counter(s, "lost"), 0u);
}

// After the window, the queue in its steady state goes back to it once what the forged messages left has drained: a
// message that arrives before then waits behind them
TEST_F(Forged, AQueueGoesBackToItsSteadyStateOnceTheForgedMessagesHaveDrained) {
    const json steady = queue({{"offered_messages_per_second", 20}, {"max_backlog_seconds", 5.0}});
    build(network(steady, steady));
    const auto mode = [this] { return linkState("RTU_1", "GW").at("delay_function").at("mode").get<std::string>(); };
    traffic(1.0, 3.0);
    at(3.0);
    ASSERT_EQ(mode(), "steady_state");
    received();
    // 300 filler messages from 3.0, 100 per second served in A: A works until about 6.0
    inject("RTU_1", forged({{"rate", 300}, {"duration", 1.0}}));
    at(5.05);  // the last forged message is sent at 3.9967: simulated until 4.9967, then until A has drained
    send("RTU_1", "R", 1.0);
    at(5.06);
    EXPECT_EQ(mode(), "simulated");
    at(10.0);
    auto got = received();
    ASSERT_EQ(got.size(), 1u);
    EXPECT_GT(got[0].time_received - got[0].time_sent, 0.9);  // behind about 0.95 s of forged messages in A
    // Drained: in its steady state again, with the delay of its load
    traffic(10.0, 11.0);
    at(12.0);
    EXPECT_EQ(mode(), "steady_state");
    got = received();
    ASSERT_FALSE(got.empty());
    EXPECT_LT(got.back().time_received - got.back().time_sent, 0.1);
}

// A "clear" in the list ends what comes before it in the list too: only what follows it counts towards the bound
TEST_F(Forged, AClearInTheListGivesBackTheRoomOfTheContingenciesBeforeIt) {
    at(1.0);
    nodeCommand("RTU_1", {{"corruption_functions", json::array({forged({{"rate", 15000}}), pattern("clear"), forged({{"rate", 15000}})})}});
    ASSERT_EQ(contingencies("RTU_1").size(), 1u);
    EXPECT_EQ(contingency("RTU_1").at("rate"), 15000.0);
}

// Read back later than the dump: the messages due in between are sent at once, at the time of the restore
TEST_F(Forged, ReadBackLaterTheMessagesDueAreSentAtOnce) {
    at(1.0);
    inject("RTU_1", forged({{"rate", 10}, {"duration", 5.0}, {"credibility", "credible"}, {"messages", {{{"id", "F"}, {"topic", "t"}, {"value", 1.0}}}}}));
    at(2.05);
    received();
    restore(dump(), 2.5);
    at(2.7);
    const auto got = received();
    ASSERT_EQ(got.size(), 6u);
    for (size_t k = 0; k < 5; k++) EXPECT_EQ(got[k].time_sent, 2.5) << k;  // those of 2.1, 2.2, 2.3, 2.4, 2.5
    EXPECT_EQ(got[5].time_sent, 1.0 + 16.0 / 10.0);
    EXPECT_EQ(counter(contingency("RTU_1"), "sent"), 18u);  // and 2.7
}

// The state read by another thread while the messages are sent: under the lock of the model, every message sent has
// its outcome counted with it
TEST_F(Forged, TheStateReadByAnotherThreadCountsEveryMessageSent) {
    nodeCommand("GW", {{"corruption_functions", json::array({kDropCheck})}});
    at(1.0);
    inject("RTU_1", forged({{"rate", 20000}, {"duration", 3.0}}));
    std::atomic<bool> done{false};
    std::atomic<uint64_t> reads{0}, mismatches{0};
    std::thread reader([&] {
        while (!done.load()) {
            json state;
            {
                std::lock_guard<std::recursive_mutex> lock(CommunicationElement::stateMutex());
                state = graph_->getNodeState("RTU_1");
            }
            const json list = state.value("integrity_contingencies", json::array());
            if (list.empty()) continue;
            const json& s = list.at(0);
            reads++;
            if (counter(s, "sent") != counter(s, "rejected") + counter(s, "lost") + counter(s, "reached_destination")) mismatches++;
        }
    });
    at(3.9);
    done = true;
    reader.join();
    EXPECT_GT(reads.load(), 10u);
    EXPECT_EQ(mismatches.load(), 0u);
}

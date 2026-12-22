/*
Copyright (c) 2026, RTE (https://www.rte-france.com)
See AUTHORS.md
SPDX-License-Identifier: MPL-2.0
This file is part of Twin-CR, a platform for real-time cyber-physical
co-simulation of power systems.
*/

// Tests of the non-credible messages and of the check that verifies them: the mark a message carries inside the model
// (InformationReceived::mark), a corruption function that loses a message at its element, the integrity functions
// that mark what they change, and the corruption function "integrity_check" (IntegrityCheck.h), on its own and on the
// elements of a network under the event loop of the orchestrator. The registry, the models and the core library are
// linked in.

#include "CommunicationElements.h"
#include "CommunicationLinks.h"
#include "FunctionRegistry.h"
#include "Information.h"
#include "NetworkGraph.h"
#include "Orchestrator.h"
#include "Tase2.h"

#include <gtest/gtest.h>
#include <nlohmann/json.hpp>
#include <ser20/archives/binary.hpp>
#include <toml++/toml.h>
#include <unistd.h>

#include <cmath>
#include <filesystem>
#include <fstream>
#include <map>
#include <memory>
#include <sstream>
#include <string>
#include <vector>

using json = nlohmann::json;
using ifm::CorruptionFunctionRegistry;
using ifm::FunctionContext;
namespace mark = message_mark;

namespace {

const tase2::SignalisationType TM = tase2::SignalisationType::TM;

tase2::Tase2Extension tagged(tase2::SignalisationType type, int validity = tase2::QUALITY_VALIDITY_GOOD) {
    return tase2::Tase2Extension("tase2_id", type, tase2::getDefaultCause(type), validity, false);
}

MeasurementReceived measurement(const std::string& id, Value value, double time, std::optional<tase2::Tase2Extension> tase2 = tagged(TM),
                                const std::string& topic = "substation_1") {
    MeasurementSent sent(id, Value(value), time, "SCADA", {0, 1, 2}, topic, std::move(tase2));
    return MeasurementReceived(sent, time + 0.25);
}

ControlReceived control(const std::string& id, Value value, double time) {
    ControlSent sent(id, value, time, "RTU_1", {2, 1, 0}, "HMI", tagged(tase2::SignalisationType::TS));
    return ControlReceived(sent, time + 0.25);
}

template <class T>
std::string clickHouseBytes(const T& info) {
    ClickHouseBinaryBuffer buffer;
    info.serialize(buffer);
    return buffer.buffer;
}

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

}  // namespace

// --- The mark -------------------------------------------------------------------------------------------------------

// What leaves the model is written field by field: the same message with and without a mark writes the same bytes and
// the same text, to the database (serialize) as to the log and the broker (the text, the fields the broker reads)
TEST(MessageMark, TheMarkNeverLeavesTheModel) {
    for (uint8_t m : {mark::kNonCredible, mark::kForged, mark::kFlagged, uint8_t(mark::kLost | mark::kLostInReset), uint8_t(255)}) {
        MeasurementReceived plain = measurement("B1_U_value", Value(225.0), 10.0);
        MeasurementReceived marked = plain;
        marked.mark = m;
        EXPECT_EQ(clickHouseBytes(marked), clickHouseBytes(plain));
        EXPECT_EQ(std::string(marked), std::string(plain));
        ControlReceived order = control("BREAKER_1", Value(1), 10.0);
        ControlReceived marked_order = order;
        marked_order.mark = m;
        EXPECT_EQ(clickHouseBytes(marked_order), clickHouseBytes(order));
        EXPECT_EQ(std::string(marked_order), std::string(order));
        // A message forwarded to a co-simulated network is a copy: its fields, the mark not among those it sends
        CycosimMeasurementReceived forwarded("GW", marked);
        EXPECT_EQ(std::string(forwarded), std::string(plain));
    }
    // A message as it was sent has no mark
    EXPECT_EQ(MeasurementReceived(MeasurementSent("x", Value(1.0), 0.0, "SCADA", {}, "t", std::nullopt), 0.0).mark, 0);
    EXPECT_EQ(ControlReceived(ControlSent("x", Value(1), 0.0, "RTU", {}, "t", std::nullopt), 0.0).mark, 0);
}

// A message held by an element keeps its mark, also through a dump; the dump of a message without a mark is the one
// written before the mark existed, so such a dump is read with the mark at 0
TEST(MessageMark, AHeldMessageKeepsItsMarkAndADumpWithoutMarksIsTheOldOne) {
    MeasurementReceived m = measurement("B1_U_value", Value(225.0), 10.0);
    m.mark = mark::kNonCredible | mark::kFlagged;
    HeldMessage held(m, false);
    held.hop = 3;
    EXPECT_EQ(held.mark, m.mark);
    const HeldMessage back = loadFromString<HeldMessage>(saveToString(held));
    EXPECT_EQ(back.mark, m.mark);
    EXPECT_EQ(back.hop, 3u);
    EXPECT_EQ(back.id, held.id);

    // The fields in the order of the dump before the mark: control, id, value, time_sent, destination, path, topic,
    // tase2_data, time_received, hop
    held.mark = 0;
    std::ostringstream before(std::ios::binary);
    {
        ser20::BinaryOutputArchive ar(before);
        ar(held.control, held.id, held.value, held.time_sent, held.destination, held.path, held.topic, held.tase2_data, held.time_received, held.hop);
    }
    EXPECT_EQ(saveToString(held), before.str());
    const HeldMessage old = loadFromString<HeldMessage>(before.str());
    EXPECT_EQ(old.mark, 0);
    EXPECT_EQ(old.hop, 3u);
}

// --- A network under the event loop -----------------------------------------------------------------------------------

namespace {

void nothing() {}

json pattern(const std::string& name, json parameters = json::object()) {
    json p = {{"type", "pattern"}, {"pattern", name}};
    p.update(parameters);
    return p;
}

// 10 ms per message, a buffer of 1.005 s of work (100 messages)
const json kQueue = {{"type", "queue"}, {"link_rate_bps", 48000}, {"message_size_bytes", 60}, {"max_backlog_seconds", 1.005}};

// RTU_1 and RTU_2 send to SCADA through the gateway GW. The links from the substations delay by 50 ms; the link from
// the gateway to the SCADA is a queue.
const json kNetwork = {
    {"links",
     {{{"from", "RTU_1"}, {"fromtype", "FIELD"}, {"to", "GW"}, {"totype", "GW"}},
      {{"from", "RTU_2"}, {"fromtype", "FIELD"}, {"to", "GW"}, {"totype", "GW"}},
      {{"from", "GW"}, {"fromtype", "GW"}, {"to", "SCADA"}, {"totype", "SCADA"}}}},
    {"links_characteristics_by_link_type",
     {{{"fromtype", "FIELD"}, {"totype", "GW"}, {"delay_function", {{"type", "fixed"}, {"delay", 0.05}}}},
      {{"fromtype", "GW"}, {"totype", "SCADA"}, {"delay_function", kQueue}}}},
};

struct Delivery {
    std::string id;
    double value;
    double time_received;
    uint8_t mark;
    bool invalid;
};

// The network above, its messages carried as the information flow model carries them: a message crosses the elements
// of its path when it is sent and is delivered at the time it shows; one that an element holds goes on from that
// element when the element lets it go.
class Network : public ::testing::Test {
    protected:
        void SetUp() override {
            const auto* test = ::testing::UnitTest::GetInstance()->current_test_info();
            dir_ = std::filesystem::temp_directory_path() / ("ifm_integrity_check_" + std::to_string(getpid()) + "_" + test->name());
            std::filesystem::create_directories(dir_);
            spdlog::set_level(spdlog::level::warn);
            std::ofstream(dir_ / "cyber_config.json") << kNetwork.dump();
            start(0.0);
            graph_ = std::make_unique<NetworkGraph>(dir_ / "cyber_config.json", "SCADA", std::nullopt, 20261216);
        }

        void TearDown() override {
            graph_.reset();
            std::filesystem::remove_all(dir_);
        }

        // A fresh orchestrator at simulation time t, its subscriptions those of the model
        void start(double t) {
            Orchestrator::create(dir_, toml::parse("[master]\nperiod = 1e7\nspeedup = 1e9\n"), t, 1e7, "ifm_integrity_check_test");
            Orchestrator::get().subscribe<MeasurementSent>([this](const MeasurementSent& sent) { carry<MeasurementReceived>(sent); });
            Orchestrator::get().subscribe<ControlSent>([this](const ControlSent& sent) { carry<ControlReceived>(sent); });
            Orchestrator::get().subscribe<MeasurementReceived>([this](const MeasurementReceived& m) { record(m); });
            Orchestrator::get().subscribe<ControlReceived>([this](const ControlReceived& c) { record(c); });
        }

        template <class Received, class Sent>
        void carry(const Sent& sent) {
            Received received(sent, now());
            received.mark = marks_.count(sent.id) ? marks_.at(sent.id) : 0;  // as a function before the first element would
            if (graph_->propagate<NetworkGraph::From::kStart>(received)) return;  // the code of the information flow model
            const double time = received.time_received;
            Orchestrator::get().emitLater(std::move(received), time);
        }

        void record(const InformationReceived& info) {
            delivered_.push_back({info.id, info.value.to_double(), info.time_received, info.mark,
                                  info.tase2_data && info.tase2_data->validity == tase2::QUALITY_VALIDITY_INVALID});
        }

        void at(double t) {
            Orchestrator::get().scheduleEvent(t, makeCallback<&nothing>());
            Orchestrator::get().run(t);
            ASSERT_EQ(Orchestrator::get().getCurrentTime(), t);
        }

        double now() const { return Orchestrator::get().getCurrentTime(); }

        // 'rtu' sends the measurement 'id' to the SCADA, now; with a mark, as if it had been given before the first element
        void send(const std::string& rtu, const std::string& id, double value, uint8_t with_mark = 0) {
            if (with_mark) marks_[id] = with_mark;
            Orchestrator::get().emit(MeasurementSent(id, Value(value), now(), "SCADA", graph_->getPath(rtu, "SCADA"), rtu, tagged(TM)));
        }

        // The SCADA sends the command 'id' to 'rtu', now
        void order(const std::string& rtu, const std::string& id, double value, uint8_t with_mark = 0) {
            if (with_mark) marks_[id] = with_mark;
            Orchestrator::get().emit(ControlSent(id, Value(value), now(), rtu, graph_->getPath("SCADA", rtu), "HMI", tagged(tase2::SignalisationType::TS)));
        }

        CommunicationLink& link(const std::string& from, const std::string& to) { return graph_->getLinkOrThrow(from, to); }
        CommunicationNode& node(const std::string& name) { return graph_->getNode(graph_->getPath(name, name).front()); }

        void linkCommand(const std::string& from, const std::string& to, const json& characteristics) {
            graph_->addCharacteristicsToLink(from, to, characteristics, Mode::Validate);
            graph_->addCharacteristicsToLink(from, to, characteristics, Mode::Execute);
        }

        void nodeCommand(const std::string& name, const json& characteristics) {
            graph_->addCharacteristicsToNode(name, characteristics, Mode::Validate);
            graph_->addCharacteristicsToNode(name, characteristics, Mode::Execute);
        }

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
        }

        // What was delivered since the last call, in the order of delivery
        std::vector<Delivery> received() {
            std::vector<Delivery> all = std::move(delivered_);
            delivered_.clear();
            return all;
        }

        std::filesystem::path dir_;
        std::unique_ptr<NetworkGraph> graph_;
        std::map<std::string, uint8_t> marks_;
        std::vector<Delivery> delivered_;
};

}  // namespace

TEST_F(Network, AMarkedMessageHeldByAStalledQueueKeepsItsMarkWhenItIsReleased) {
    at(10.0);
    linkCommand("GW", "SCADA", {{"delay_function", pattern("stall", {{"duration", 5.0}})}});
    at(11.0);
    send("RTU_1", "A", 1.0, mark::kNonCredible);
    send("RTU_1", "B", 2.0);
    at(14.0);
    EXPECT_TRUE(received().empty());
    // Through a dump while held
    restore(dump(), 14.0);
    at(16.0);
    const auto got = received();
    ASSERT_EQ(got.size(), 2u);
    EXPECT_EQ(got[0].id, "A");
    EXPECT_EQ(got[0].mark, mark::kNonCredible);
    EXPECT_EQ(got[1].id, "B");
    EXPECT_EQ(got[1].mark, 0);
}


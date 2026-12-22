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
#include "IntegrityFunctions.h"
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

// --- A corruption function loses a message: "drop" of plausibility_check ---------------------------------------------

namespace {

json rangeCheck(const std::string& action, double max = 100.0) {
    return {{"type", "plausibility_check"}, {"plausibility", {{"min", 0.0}, {"max", max}}}, {"action", action}};
}

int64_t judged(const json& state) { return state.at("judged").get<int64_t>(); }

}  // namespace

TEST(PlausibilityCheckDrop, ARejectedValueIsLostAtTheElementAndAnAcceptedOneIsNot) {
    auto check = CorruptionFunctionRegistry::get().create(rangeCheck("drop"), FunctionContext{1, 0.0});
    MeasurementReceived in_range = measurement("X", Value(50.0), 1.0);
    check->apply(in_range);
    EXPECT_EQ(in_range.mark, 0);
    MeasurementReceived out = measurement("X", Value(150.0), 2.0);
    check->apply(out);
    EXPECT_EQ(out.mark, mark::kLost);
    EXPECT_EQ(out.value.to_double(), 150.0);  // not changed, not flagged: lost
    EXPECT_EQ(out.tase2_data->validity, tase2::QUALITY_VALIDITY_GOOD);
    const json s = check->state(2.0);
    EXPECT_EQ(s.at("rejected"), 1);
    EXPECT_EQ(s.at("rejected_by").at("range"), 1);
    // A command is dropped like a measurement
    json on_orders = rangeCheck("drop", 1.0);
    on_orders["kinds"] = {"control"};
    auto orders = CorruptionFunctionRegistry::get().create(on_orders, FunctionContext{1, 0.0});
    ControlReceived order = control("BREAKER_1", Value(2), 1.0);
    orders->apply(order);
    EXPECT_EQ(order.mark, mark::kLost);
    ControlReceived good = control("BREAKER_1", Value(1), 2.0);
    orders->apply(good);
    EXPECT_EQ(good.mark, 0);
}

TEST_F(Network, AValueThatTheCheckDropsGoesNoFurtherAndTheQueueBeforeServedIt) {
    // At the SCADA node: a check that drops, then one that counts what reaches it
    nodeCommand("SCADA", {{"corruption_functions", {rangeCheck("drop"), rangeCheck("count", 1000.0)}}});
    at(1.0);
    send("RTU_1", "A", 50.0);
    send("RTU_1", "B", 150.0);
    send("RTU_2", "C", 60.0);
    at(2.0);
    const auto got = received();
    ASSERT_EQ(got.size(), 2u);
    EXPECT_EQ(got[0].id, "A");
    EXPECT_EQ(got[1].id, "C");
    const json functions = graph_->getNodeState("SCADA").at("corruption_functions");
    EXPECT_EQ(functions.at(0).at("rejected"), 1);
    EXPECT_EQ(judged(functions.at(1)), 2);  // the later function of the list never saw B
    // B crossed the queue of the link before the node: it was served there
    EXPECT_EQ(graph_->getLinkState("GW", "SCADA").at("delay_function").at("served"), 3);
}

TEST_F(Network, AHeldMessageThatTheCheckOfItsElementDropsAtItsReleaseGoesNoFurther) {
    // The check is on the stalled link itself: it acts when the link lets the message go
    linkCommand("GW", "SCADA", {{"corruption_functions", {rangeCheck("drop")}}});
    nodeCommand("SCADA", {{"corruption_functions", {rangeCheck("count", 1000.0)}}});
    at(10.0);
    linkCommand("GW", "SCADA", {{"delay_function", pattern("stall", {{"duration", 5.0}})}});
    at(11.0);
    send("RTU_1", "A", 50.0);
    send("RTU_1", "B", 150.0);
    send("RTU_1", "C", 70.0);
    at(14.0);
    EXPECT_TRUE(received().empty());
    at(16.0);
    const auto got = received();
    ASSERT_EQ(got.size(), 2u);
    EXPECT_EQ(got[0].id, "A");
    EXPECT_EQ(got[1].id, "C");
    EXPECT_EQ(graph_->getLinkState("GW", "SCADA").at("corruption_functions").at(0).at("rejected"), 1);
    EXPECT_EQ(judged(graph_->getNodeState("SCADA").at("corruption_functions").at(0)), 2);
}

TEST_F(Network, AMessageThatABackupCarriesIsDroppedByTheCheckOfItsElement) {
    linkCommand("GW", "SCADA", {{"corruption_functions", {rangeCheck("drop")}},
                                {"backup", {{"switchover", 0.0}, {"delay_function", {{"type", "fixed"}, {"delay", 0.2}}}}}});
    at(1.0);
    linkCommand("GW", "SCADA", {{"drop_function", pattern("failure")}});
    at(2.0);
    ASSERT_TRUE(graph_->getLinkState("GW", "SCADA").at("backup").at("carrying").get<bool>());
    send("RTU_1", "A", 50.0);
    send("RTU_1", "B", 150.0);
    at(3.0);
    const auto got = received();
    ASSERT_EQ(got.size(), 1u);
    EXPECT_EQ(got[0].id, "A");
    EXPECT_NEAR(got[0].time_received, 2.25, 1e-9);  // 50 ms, then 200 ms on the backup
}

// --- Integrity functions that mark what they change -------------------------------------------------------------------

namespace {

std::shared_ptr<CorruptionFunction> make(const json& config, uint64_t seed = 42, double now = 0.0) {
    return CorruptionFunctionRegistry::get().create(config, FunctionContext{seed, now});
}

std::string refusal(const json& config) {
    try {
        FunctionContext context{42, 0.0};
        context.validate_only = true;
        CorruptionFunctionRegistry::get().create(config, context);
    } catch (const std::invalid_argument& e) {
        return e.what();
    }
    return "";
}

// One description of each effect, with the parameters it needs and a window from t = 5 to t = 50
std::vector<json> everyEffect() {
    const json window = {{"start", 5.0}, {"duration", 45.0}};
    std::vector<json> effects = {
        {{"type", "bias"}, {"value", 2.5}},
        {{"type", "bias"}, {"value", 0.1}, {"relative", true}, {"kinds", {"analogue", "control"}}},
        {{"type", "gain"}, {"factor", 1.5}, {"kinds", {"control"}}},
        {{"type", "drift"}, {"rate", 0.3}, {"cap", 4.0}},
        {{"type", "noise"}, {"stddev", 1.0}},
        {{"type", "spikes"}, {"probability", 0.3}, {"magnitude", 10.0}},
        {{"type", "constant"}, {"value", 7.0}, {"kinds", {"analogue", "status", "control"}}},
        {{"type", "frozen"}, {"kinds", {"analogue", "status"}}},
        {{"type", "replay"}, {"record", 5.0}},
        {{"type", "wrong_state"}},
        {{"type", "wrong_state"}, {"kinds", {"control"}}},
        {{"type", "quality"}, {"validity", "questionable"}},
        {{"type", "quality"}, {"validity", "invalid"}},
        {{"type", "constant"}, {"value", 1.0}, {"signals", {"S*"}}},
    };
    for (auto& e : effects) e.update(window);
    return effects;
}

// The messages a function sees: real measurements, states as integers and booleans, orders, with and without TASE.2
// data, some before and after the window, some out of order
std::vector<std::pair<bool, MeasurementReceived>> traffic() {
    std::vector<std::pair<bool, MeasurementReceived>> messages;
    const auto add = [&](const std::string& id, Value value, double t, std::optional<tase2::Tase2Extension> tase2) {
        MeasurementSent sent(id, value, t, "SCADA", {}, "substation_1", std::move(tase2));
        messages.emplace_back(false, MeasurementReceived(sent, t));
    };
    for (int i = 0; i < 120; i++) {
        const double t = 0.5 * i + (i % 7 == 3 ? -1.2 : 0.0);  // now and then a message that leaves late
        add("A_U_value", Value(100.0 + std::sin(0.1 * i)), t, tagged(TM));
        add("S_state", Value(i % 3), t, tagged(tase2::SignalisationType::TS));
        add("B_bool", Value(i % 2 == 0), t, std::nullopt);
        add("R_raw", Value(50.0 + i), t, std::nullopt);
        messages.emplace_back(true, MeasurementReceived(MeasurementSent("ORDER", Value(i % 2), t, "RTU", {}, "HMI", std::nullopt), t));
        messages.emplace_back(true, MeasurementReceived(MeasurementSent("SETPOINT", Value(10.0 + i), t, "RTU", {}, "HMI", std::nullopt), t));
    }
    return messages;
}

// What a function delivers for each message of the traffic: the value, the validity, the mark
struct Seen {
    double value;
    int validity;
    uint8_t mark;
    bool operator==(const Seen&) const = default;
};

std::vector<Seen> run(CorruptionFunction& f) {
    std::vector<Seen> seen;
    for (auto& [is_control, m] : traffic()) {
        if (is_control) {
            ControlReceived c(ControlSent(m.id, m.value, m.time_sent, m.destination, {}, m.topic, m.tase2_data), m.time_received);
            f.apply(c);
            seen.push_back({c.value.to_double(), c.tase2_data ? c.tase2_data->validity : -1, c.mark});
        } else {
            f.apply(m);
            seen.push_back({m.value.to_double(), m.tase2_data ? m.tase2_data->validity : -1, m.mark});
        }
    }
    return seen;
}

}  // namespace

// "non_credible" without "plausibility": the values of the effect as without credibility, and the mark on each message
// the function changed (its value or its validity), on none other
TEST(NonCredibleWithoutPlausibility, TheValuesOfTheEffectAndTheMarkOnWhatItChanges) {
    for (const json& effect : everyEffect()) {
        json marking = effect;
        marking["credibility"] = "non_credible";
        ASSERT_EQ(refusal(marking), "") << marking.dump();
        auto plain = make(effect);
        auto marked = make(marking);
        const auto as_configured = run(*plain);
        const auto with_mark = run(*marked);
        const auto untouched = run(*make({{"type", "bias"}, {"value", 0.0}, {"start", 1e9}}));  // the traffic as it came
        ASSERT_EQ(with_mark.size(), as_configured.size());
        size_t changed = 0;
        for (size_t i = 0; i < with_mark.size(); i++) {
            EXPECT_EQ(with_mark[i].value, as_configured[i].value) << effect.dump() << " message " << i;
            EXPECT_EQ(with_mark[i].validity, as_configured[i].validity) << effect.dump() << " message " << i;
            EXPECT_EQ(as_configured[i].mark, 0) << effect.dump();
            const bool differs = as_configured[i].value != untouched[i].value || as_configured[i].validity != untouched[i].validity;
            EXPECT_EQ(with_mark[i].mark, differs ? mark::kNonCredible : 0) << effect.dump() << " message " << i;
            changed += differs;
        }
        EXPECT_GT(changed, 0u) << effect.dump();
        EXPECT_EQ(marked->state(60.0), plain->state(60.0)) << effect.dump();
    }
}

// With "plausibility" the values are those of today's non-credible falsification, and the mark is on what it changed;
// "credible" and no credibility never mark
TEST(NonCredibleWithPlausibility, TodaysValuesAndTheMarkOnWhatItChanges) {
    const json plausibility = {{"min", 0.0}, {"max", 120.0}, {"abs_tolerance", 1.0}};
    for (const json& effect : {json{{"type", "bias"}, {"value", 0.5}}, json{{"type", "noise"}, {"stddev", 3.0}}, json{{"type", "out_of_range"}},
                               json{{"type", "constant"}, {"value", 50.0}}, json{{"type", "quality"}, {"validity", "invalid"}}}) {
        json non_credible = effect;
        non_credible["credibility"] = "non_credible";
        non_credible["plausibility"] = plausibility;
        const auto untouched = run(*make({{"type", "bias"}, {"value", 0.0}, {"start", 1e9}}));
        const auto with_mark = run(*make(non_credible));
        size_t changed = 0;
        for (size_t i = 0; i < with_mark.size(); i++) {
            const bool differs = with_mark[i].value != untouched[i].value || with_mark[i].validity != untouched[i].validity;
            EXPECT_EQ(with_mark[i].mark, differs ? mark::kNonCredible : 0) << non_credible.dump() << " message " << i;
            changed += differs;
        }
        EXPECT_GT(changed, 0u) << non_credible.dump();
        if (effect.at("type") == "out_of_range" || effect.at("type") == "quality") continue;  // non-credible by nature only
        json credible = non_credible;
        credible["credibility"] = "credible";
        for (const auto& s : run(*make(credible))) EXPECT_EQ(s.mark, 0) << credible.dump();
    }
    for (const json& effect : everyEffect())
        for (const auto& s : run(*make(effect))) EXPECT_EQ(s.mark, 0) << effect.dump();
}

TEST(NonCredibleWithPlausibility, TodaysRefusalsStayWhenPlausibilityIsGiven) {
    const json range = {{"min", 0.0}, {"max", 10.0}};
    for (const char* type : {"frozen", "replay", "wrong_state"}) {
        json f = {{"type", type}, {"credibility", "non_credible"}, {"plausibility", range}};
        if (std::string(type) == "replay") f["record"] = 1.0;
        EXPECT_NE(refusal(f).find("cannot be \"non_credible\""), std::string::npos) << f.dump() << ": " << refusal(f);
        f.erase("plausibility");
        EXPECT_EQ(refusal(f), "") << f.dump();
    }
    EXPECT_NE(refusal({{"type", "quality"}, {"validity", "questionable"}, {"credibility", "non_credible"}, {"plausibility", range}}).find("cannot be \"non_credible\""),
              std::string::npos);
    EXPECT_EQ(refusal({{"type", "quality"}, {"validity", "questionable"}, {"credibility", "non_credible"}}), "");
    EXPECT_NE(refusal({{"type", "bias"}, {"value", 1.0}, {"credibility", "non_credible"}, {"plausibility", {{"max_rate", 1.0}}}}).find("a rate alone"),
              std::string::npos);
    EXPECT_NE(refusal({{"type", "bias"}, {"value", 1.0}, {"credibility", "credible"}}).find("needs a 'plausibility' check"), std::string::npos);
    // An effect that is non-credible by nature needs its range, as before
    const std::string invalid_state = refusal({{"type", "invalid_state"}, {"credibility", "non_credible"}});
    EXPECT_NE(invalid_state.find("needs a 'plausibility' check"), std::string::npos) << invalid_state;
    const std::string out_of_range = refusal({{"type", "out_of_range"}, {"credibility", "non_credible"}});
    EXPECT_NE(out_of_range.find("needs a 'plausibility' check"), std::string::npos) << out_of_range;
}

TEST(NonCredibleWithoutPlausibility, ADumpInTheMiddleKeepsTheMarking) {
    const json f = {{"type", "noise"}, {"stddev", 1.0}, {"credibility", "non_credible"}};
    auto straight = make(f);
    const auto expected = run(*straight);
    auto first = std::dynamic_pointer_cast<ifm::IntegrityFunction>(make(f));
    ASSERT_TRUE(first);
    std::vector<Seen> resumed;
    auto messages = traffic();
    const auto pass = [&resumed](CorruptionFunction& g, std::pair<bool, MeasurementReceived>& message) {
        auto& [is_control, m] = message;
        if (is_control) {
            ControlReceived c(ControlSent(m.id, m.value, m.time_sent, m.destination, {}, m.topic, m.tase2_data), m.time_received);
            g.apply(c);
            resumed.push_back({c.value.to_double(), c.tase2_data ? c.tase2_data->validity : -1, c.mark});
        } else {
            g.apply(m);
            resumed.push_back({m.value.to_double(), m.tase2_data ? m.tase2_data->validity : -1, m.mark});
        }
    };
    for (size_t i = 0; i < messages.size() / 2; i++) pass(*first, messages[i]);
    auto second = loadFromString<ifm::IntegrityFunction>(saveToString(*first));
    for (size_t i = messages.size() / 2; i < messages.size(); i++) pass(second, messages[i]);
    EXPECT_EQ(resumed, expected);
}

TEST(NonCredibleWithoutPlausibility, PatternsTakeIt) {
    const auto pattern_refusal = [](const json& p) { return refusal(p); };
    json frozen = pattern("frozen_values", {{"credibility", "non_credible"}, {"duration", 10}});
    EXPECT_EQ(pattern_refusal(frozen), "");
    frozen["plausibility"] = {{"min", 0}, {"max", 10}};
    EXPECT_NE(pattern_refusal(frozen).find("cannot be \"non_credible\""), std::string::npos) << pattern_refusal(frozen);
    EXPECT_EQ(pattern_refusal(pattern("replayed_values", {{"credibility", "non_credible"}, {"record", 2}, {"duration", 10}})), "");
    EXPECT_EQ(pattern_refusal(pattern("bad_quality", {{"credibility", "non_credible"}, {"validity", "questionable"}})), "");
    EXPECT_NE(pattern_refusal(pattern("bad_quality", {{"plausibility", {{"min", 0}}}})).find("unknown parameter 'plausibility'"), std::string::npos);
    // wrong_states: without plausibility another valid state, marked; with the valid positions, a position that does not exist
    auto wrong = make(pattern("wrong_states", {{"credibility", "non_credible"}}));
    MeasurementReceived state = measurement("S_state", Value(true), 1.0, tagged(tase2::SignalisationType::TS));
    wrong->apply(state);
    EXPECT_EQ(state.value.to_double(), 0.0);
    EXPECT_EQ(state.mark, mark::kNonCredible);
    EXPECT_NE(pattern_refusal(pattern("wrong_states", {{"credibility", "non_credible"}, {"value", 5}})).find("'value'"), std::string::npos);
    auto invalid = make(pattern("wrong_states", {{"credibility", "non_credible"}, {"plausibility", {{"min", 0}, {"max", 2}}}}));
    MeasurementReceived position = measurement("S_state", Value(1), 1.0, tagged(tase2::SignalisationType::TS));
    invalid->apply(position);
    EXPECT_EQ(position.value.to_double(), 3.0);
    EXPECT_EQ(position.mark, mark::kNonCredible);
    // A falsified value laid as a contingency
    auto bias = make(pattern("falsified_values", {{"bias", 1.0}, {"credibility", "non_credible"}}));
    MeasurementReceived value = measurement("A_U_value", Value(10.0), 1.0);
    bias->apply(value);
    EXPECT_EQ(value.value.to_double(), 11.0);
    EXPECT_EQ(value.mark, mark::kNonCredible);
}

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
#include "IntegrityCheck.h"
#include "IntegrityFunctions.h"
#include "IntegrityRecord.h"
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

// A message with the mark it has as the message in progress (MessageMark.h): pass() gives it to a function as an
// element does, the mark in progress being its mark for the call, and keeps what the function left of it
template <class T>
struct Marked : T {
    Marked(const T& message, uint8_t with_mark = 0) : T(message), mark(with_mark) {}
    uint8_t mark = 0;
};

template <class T>
void pass(CorruptionFunction& function, Marked<T>& message) {
    message_mark::current() = message.mark;
    function.apply(static_cast<T&>(message));
    message.mark = message_mark::current();
    message_mark::current() = 0;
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

// The mark is kept outside the message: a delivery that the event loop schedules (Orchestrator::emitLater, makeCallback
// in EventQueue.h) allocates the message with 8 bytes more, 224 bytes for a message of 216, which is a block size of the
// allocator; 8 bytes more in the message take the next block size and cost several per cent of the time of the event
// loop at national size. The sizes on this platform must stay those of the model before the mark.
TEST(MessageMark, TheMessagesKeepTheirSizeOnThisPlatform) {
#if defined(__x86_64__) && defined(__linux__) && defined(__GLIBCXX__)
    EXPECT_EQ(sizeof(MeasurementReceived), 216u);
    EXPECT_EQ(sizeof(ControlReceived), 216u);
#else
    GTEST_SKIP() << "sizes known for x86-64 Linux with libstdc++ only";
#endif
}

// A message held by an element keeps its mark, also through a dump; the dump of a message without a mark is the one
// written before the mark existed, so such a dump is read with the mark at 0
TEST(MessageMark, AHeldMessageKeepsItsMarkAndADumpWithoutMarksIsTheOldOne) {
    MeasurementReceived m = measurement("B1_U_value", Value(225.0), 10.0);
    const uint8_t marked = mark::kNonCredible | mark::kFlagged;
    HeldMessage held(m, false, marked);
    held.hop = 3;
    EXPECT_EQ(held.mark, marked);
    const HeldMessage back = loadFromString<HeldMessage>(saveToString(held));
    EXPECT_EQ(back.mark, marked);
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
            observe();
        }

        // The mark of each marked message delivered, by its identifier and time of delivery
        void observe() {
            graph_->setMarkedDeliveryObserver([this](const InformationReceived& info, uint8_t m) { delivered_marks_[{info.id, info.time_received}] = m; });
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
            // As a function before the first element would mark it; a message without a mark finds the mark at 0, as
            // the end of the path before left it. Then the code of the information flow model
            if (auto it = marks_.find(sent.id); it != marks_.end()) message_mark::current() = it->second;
            const bool lost = graph_->propagate<NetworkGraph::From::kStart>(received);
            graph_->pathEnded(received, lost);
            if (lost) return;
            const double time = received.time_received;
            Orchestrator::get().emitLater(std::move(received), time);
        }

        void record(const InformationReceived& info) {
            uint8_t m = 0;
            if (auto it = delivered_marks_.find({info.id, info.time_received}); it != delivered_marks_.end()) {
                m = it->second;
                delivered_marks_.erase(it);
            }
            delivered_.push_back({info.id, info.value.to_double(), info.time_received, m,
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
            observe();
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
        std::map<std::pair<std::string, double>, uint8_t> delivered_marks_;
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

// Each message starts its path without a mark, whatever became of the marked one before it: delivered, lost at an
// element, held by one (it keeps its mark and has it again when it goes on)
TEST_F(Network, EachMessageStartsItsPathWithoutAMark) {
    nodeCommand("SCADA", {{"corruption_functions", {{{"type", "integrity_check"}, {"action", "count"}}}}});
    const auto counted = [this] { return graph_->getNodeState("SCADA").at("corruption_functions").at(0).at("counted").get<int>(); };
    // After a marked message that is delivered
    at(1.0);
    send("RTU_1", "A", 1.0, mark::kNonCredible);
    EXPECT_EQ(mark::current(), 0);
    send("RTU_1", "B", 2.0);
    // After a marked message lost at an element
    nodeCommand("GW", {{"corruption_functions", {{{"type", "integrity_check"}}}}});
    at(2.0);
    send("RTU_1", "C", 3.0, mark::kNonCredible);
    EXPECT_EQ(mark::current(), 0);
    send("RTU_1", "D", 4.0);
    // After a marked message that an element holds; it is delivered marked when it goes on
    nodeCommand("GW", {{"corruption_functions", json::array()}});
    linkCommand("RTU_1", "GW", {{"delay_function", kQueue}});
    at(3.0);
    linkCommand("RTU_1", "GW", {{"delay_function", pattern("stall", {{"duration", 2.0}})}});
    at(3.5);
    send("RTU_1", "E", 5.0, mark::kNonCredible);
    EXPECT_EQ(mark::current(), 0);
    send("RTU_2", "F", 6.0);
    at(4.5);
    EXPECT_EQ(counted(), 1);  // A only so far
    at(9.0);
    EXPECT_EQ(mark::current(), 0);
    std::map<std::string, uint8_t> got;
    for (const auto& d : received()) got[d.id] = d.mark;
    EXPECT_EQ(got, (std::map<std::string, uint8_t>{{"A", mark::kNonCredible}, {"B", 0}, {"D", 0}, {"E", mark::kNonCredible}, {"F", 0}}));
    EXPECT_EQ(counted(), 2);  // A and E
}

// The reset goes by the time a message leaves the element, not by the time it was sent: a message sent before the
// rejected one, held on its way on another branch, reaches the check within the reset and is lost in it
TEST_F(Network, AMessageSentBeforeTheRejectedOneIsLostInItsResetWhenItLeavesWithinIt) {
    nodeCommand("SCADA", {{"corruption_functions", {{{"type", "integrity_check"}, {"session_reset", 5}}}}});
    linkCommand("RTU_1", "GW", {{"delay_function", kQueue}});
    at(10.0);
    linkCommand("RTU_1", "GW", {{"delay_function", pattern("stall", {{"duration", 4.0}})}});  // until t = 14
    at(10.5);
    send("RTU_1", "A", 1.0);  // credible, held on RTU_1 -> GW
    at(12.0);
    send("RTU_2", "C", 2.0, mark::kNonCredible);  // rejected at the SCADA, which comes from GW as A will: reset until t = 17
    at(20.0);
    EXPECT_TRUE(received().empty());
    const json check = graph_->getNodeState("SCADA").at("corruption_functions").at(0);
    EXPECT_EQ(check.at("rejected"), 1);
    EXPECT_EQ(check.at("lost_in_reset"), 1);  // A
}

// A held message that the check of the element that held it rejects when it is released: its path ends there, before
// the end of a path, and the mark in progress is still given back (the next message starts without it)
TEST_F(Network, AHeldMessageRejectedWhenItIsReleasedLeavesNoMark) {
    linkCommand("GW", "SCADA", {{"corruption_functions", {{{"type", "integrity_check"}}}}});
    at(10.0);
    linkCommand("GW", "SCADA", {{"delay_function", pattern("stall", {{"duration", 4.0}})}});
    at(10.5);
    send("RTU_1", "A", 1.0, mark::kNonCredible);
    at(16.0);
    EXPECT_EQ(mark::current(), 0);
    EXPECT_EQ(graph_->getLinkState("GW", "SCADA").at("corruption_functions").at(0).at("rejected"), 1);
    send("RTU_2", "B", 2.0);
    at(20.0);
    const auto got = received();
    ASSERT_EQ(got.size(), 1u);
    EXPECT_EQ(got[0].id, "B");
    EXPECT_EQ(got[0].mark, 0);
    EXPECT_EQ(graph_->getLinkState("GW", "SCADA").at("corruption_functions").at(0).at("rejected"), 1);
}

// Two models used in turn on one thread: the marks of one never reach the other
TEST_F(Network, TwoModelsUsedInTurnDoNotSeeEachOthersMark) {
    NetworkGraph other(dir_ / "cyber_config.json", "SCADA", std::nullopt, 7);
    std::vector<uint8_t> marked_in_other;
    other.setMarkedDeliveryObserver([&marked_in_other](const InformationReceived&, uint8_t m) { marked_in_other.push_back(m); });
    linkCommand("RTU_1", "GW", {{"corruption_functions", {{{"type", "bias"}, {"value", 1.0}, {"credibility", "non_credible"}}}}});
    at(1.0);
    for (int i = 0; i < 5; i++) {
        send("RTU_1", "A" + std::to_string(i), 1.0);  // marked by the bias of this model
        MeasurementReceived m(MeasurementSent("O" + std::to_string(i), Value(1.0), now(), "SCADA", other.getPath("RTU_1", "SCADA"), "RTU_1", tagged(TM)), now());
        const bool lost = other.propagate<NetworkGraph::From::kStart>(m);
        other.pathEnded(m, lost);
        EXPECT_FALSE(lost);
    }
    at(2.0);
    EXPECT_TRUE(marked_in_other.empty());
    EXPECT_EQ(other.integrityRecord(), nullptr);
    const auto got = received();
    ASSERT_EQ(got.size(), 5u);
    for (const auto& d : got) EXPECT_EQ(d.mark, mark::kNonCredible) << d.id;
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
    Marked<MeasurementReceived> in_range = measurement("X", Value(50.0), 1.0);
    pass(*check, in_range);
    EXPECT_EQ(in_range.mark, 0);
    Marked<MeasurementReceived> out = measurement("X", Value(150.0), 2.0);
    pass(*check, out);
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
    Marked<ControlReceived> order = control("BREAKER_1", Value(2), 1.0);
    pass(*orders, order);
    EXPECT_EQ(order.mark, mark::kLost);
    Marked<ControlReceived> good = control("BREAKER_1", Value(1), 2.0);
    pass(*orders, good);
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
            Marked<ControlReceived> c(ControlReceived(ControlSent(m.id, m.value, m.time_sent, m.destination, {}, m.topic, m.tase2_data), m.time_received));
            pass(f, c);
            seen.push_back({c.value.to_double(), c.tase2_data ? c.tase2_data->validity : -1, c.mark});
        } else {
            Marked<MeasurementReceived> v(m);
            pass(f, v);
            seen.push_back({v.value.to_double(), v.tase2_data ? v.tase2_data->validity : -1, v.mark});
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
    // An effect that is non-credible by nature needs its range, and the refusal says so
    const std::string invalid_state = refusal({{"type", "invalid_state"}, {"credibility", "non_credible"}});
    EXPECT_NE(invalid_state.find("give the valid positions as \"positions\""), std::string::npos) << invalid_state;
    const std::string out_of_range = refusal({{"type", "out_of_range"}, {"credibility", "non_credible"}});
    EXPECT_NE(out_of_range.find("give the range to leave as \"plausibility\""), std::string::npos) << out_of_range;
    EXPECT_EQ(refusal({{"type", "invalid_state"}, {"credibility", "non_credible"}, {"positions", {{"min", 0}, {"max", 2}}}}), "");
    EXPECT_EQ(refusal({{"type", "out_of_range"}, {"credibility", "non_credible"}, {"plausibility", {{"max", 10}}}}), "");
}

// A state that travels as a real number takes another valid position, non-credible: the valid positions are given
// in "positions", which asks no value to fail a check; with "plausibility" the meaning stays (a position that does not
// exist, for the pattern)
TEST(NonCredibleWithoutPlausibility, AValidWrongStateOfAStateThatTravelsAsARealNumber) {
    const std::string breaker = "NETWORK_G1_breaker_state_value";
    const json positions = {{"min", 1}, {"max", 2}};
    const json function = {{"type", "wrong_state"}, {"kinds", {"analogue"}}, {"signals", {breaker}}, {"positions", positions}, {"credibility", "non_credible"}};
    ASSERT_EQ(refusal(function), "");
    auto wrong = make(function);
    Marked<MeasurementReceived> open = measurement(breaker, Value(2.0), 1.0);
    pass(*wrong, open);
    EXPECT_EQ(open.value.to_double(), 1.0);  // another valid position
    EXPECT_TRUE(std::holds_alternative<double>(open.value.value));
    EXPECT_EQ(open.mark, mark::kNonCredible);
    Marked<MeasurementReceived> other = measurement("NETWORK_B1_U_value", Value(225.0), 1.0);
    pass(*wrong, other);
    EXPECT_EQ(other.mark, 0);

    // The same, laid as a contingency
    auto laid = make(pattern("wrong_states", {{"kinds", {"analogue"}}, {"signals", {breaker}}, {"positions", positions}, {"credibility", "non_credible"}}));
    Marked<MeasurementReceived> closed = measurement(breaker, Value(1.0), 1.0);
    pass(*laid, closed);
    EXPECT_EQ(closed.value.to_double(), 2.0);
    EXPECT_EQ(closed.mark, mark::kNonCredible);
    // Without credibility, the positions only: no mark
    auto plain = make(pattern("wrong_states", {{"kinds", {"analogue"}}, {"signals", {breaker}}, {"positions", positions}}));
    Marked<MeasurementReceived> unmarked = measurement(breaker, Value(1.0), 1.0);
    pass(*plain, unmarked);
    EXPECT_EQ(unmarked.value.to_double(), 2.0);
    EXPECT_EQ(unmarked.mark, 0);

    // With "plausibility", as before: the pattern delivers a position that does not exist
    auto invalid = make(pattern("wrong_states", {{"kinds", {"analogue"}}, {"signals", {breaker}}, {"plausibility", positions}, {"credibility", "non_credible"}}));
    Marked<MeasurementReceived> nowhere = measurement(breaker, Value(1.0), 1.0);
    pass(*invalid, nowhere);
    EXPECT_EQ(nowhere.value.to_double(), 3.0);
    EXPECT_EQ(nowhere.mark, mark::kNonCredible);

    // What to write
    json both = function;
    both["plausibility"] = positions;
    EXPECT_NE(refusal(both).find("give the valid positions once"), std::string::npos) << refusal(both);
    json credible = function;
    credible["credibility"] = "credible";
    EXPECT_NE(refusal(credible).find("'credibility' needs a 'plausibility' check"), std::string::npos) << refusal(credible);
    for (const json& wrong_positions : {json{{"min", 1}}, json{{"min", 2}, {"max", 1}}, json{{"min", "1"}, {"max", 2}}, json::array({1, 2})}) {
        json f = function;
        f["positions"] = wrong_positions;
        EXPECT_NE(refusal(f).find("'positions' must be {\"min\": ..., \"max\": ...}"), std::string::npos) << f.dump() << ": " << refusal(f);
    }
    EXPECT_NE(refusal({{"type", "bias"}, {"value", 1.0}, {"positions", positions}}).find("unknown parameter 'positions'"), std::string::npos);
}

TEST(NonCredibleWithoutPlausibility, ADumpInTheMiddleKeepsTheMarking) {
    const json f = {{"type", "noise"}, {"stddev", 1.0}, {"credibility", "non_credible"}};
    auto straight = make(f);
    const auto expected = run(*straight);
    auto first = std::dynamic_pointer_cast<ifm::IntegrityFunction>(make(f));
    ASSERT_TRUE(first);
    std::vector<Seen> resumed;
    auto messages = traffic();
    const auto pass_on = [&resumed](CorruptionFunction& g, std::pair<bool, MeasurementReceived>& message) {
        auto& [is_control, m] = message;
        if (is_control) {
            Marked<ControlReceived> c(ControlReceived(ControlSent(m.id, m.value, m.time_sent, m.destination, {}, m.topic, m.tase2_data), m.time_received));
            pass(g, c);
            resumed.push_back({c.value.to_double(), c.tase2_data ? c.tase2_data->validity : -1, c.mark});
        } else {
            Marked<MeasurementReceived> v(m);
            pass(g, v);
            resumed.push_back({v.value.to_double(), v.tase2_data ? v.tase2_data->validity : -1, v.mark});
        }
    };
    for (size_t i = 0; i < messages.size() / 2; i++) pass_on(*first, messages[i]);
    auto second = loadFromString<ifm::IntegrityFunction>(saveToString(*first));
    for (size_t i = messages.size() / 2; i < messages.size(); i++) pass_on(second, messages[i]);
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
    Marked<MeasurementReceived> state = measurement("S_state", Value(true), 1.0, tagged(tase2::SignalisationType::TS));
    pass(*wrong, state);
    EXPECT_EQ(state.value.to_double(), 0.0);
    EXPECT_EQ(state.mark, mark::kNonCredible);
    EXPECT_NE(pattern_refusal(pattern("wrong_states", {{"credibility", "non_credible"}, {"value", 5}})).find("'value'"), std::string::npos);
    auto invalid = make(pattern("wrong_states", {{"credibility", "non_credible"}, {"plausibility", {{"min", 0}, {"max", 2}}}}));
    Marked<MeasurementReceived> position = measurement("S_state", Value(1), 1.0, tagged(tase2::SignalisationType::TS));
    pass(*invalid, position);
    EXPECT_EQ(position.value.to_double(), 3.0);
    EXPECT_EQ(position.mark, mark::kNonCredible);
    // A falsified value laid as a contingency
    auto bias = make(pattern("falsified_values", {{"bias", 1.0}, {"credibility", "non_credible"}}));
    Marked<MeasurementReceived> value = measurement("A_U_value", Value(10.0), 1.0);
    pass(*bias, value);
    EXPECT_EQ(value.value.to_double(), 11.0);
    EXPECT_EQ(value.mark, mark::kNonCredible);
}

// --- integrity_check ---------------------------------------------------------------------------------------------------

namespace {

// A check at vertex 'vertex', on a link (whose messages all come from that vertex) or on a node
std::shared_ptr<CorruptionFunction> check(const json& parameters, uint64_t vertex = 1, bool on_link = false) {
    json config = {{"type", "integrity_check"}};
    if (!parameters.is_null()) config.update(parameters);
    FunctionContext context{7, 0.0};
    context.vertex = vertex;
    context.link = on_link;
    return CorruptionFunctionRegistry::get().create(config, context);
}

// A measurement that leaves the element at 'leaves', sent at 'sent' (by default just before), along the path 'path'
Marked<MeasurementReceived> at(const std::string& id, double leaves, uint8_t with_mark = 0, std::vector<graaf::vertex_id_t> path = {0, 1, 2},
                       std::optional<double> sent = std::nullopt, std::optional<tase2::Tase2Extension> tase2 = tagged(TM)) {
    Marked<MeasurementReceived> m = measurement(id, Value(10.0), sent.value_or(leaves - 0.25), std::move(tase2));
    m.time_received = leaves;
    m.path = std::move(path);
    m.mark = with_mark;
    return m;
}

int64_t count(const json& state, const char* key) { return state.at(key).get<int64_t>(); }

}  // namespace

TEST(IntegrityCheck, ACredibleMessagePassesEveryAction) {
    for (const char* action : {"drop", "flag", "count", "trust"}) {
        auto c = check({{"action", action}});
        Marked<MeasurementReceived> m = at("A", 1.0);
        const MeasurementReceived before = m;
        pass(*c, m);
        EXPECT_EQ(m.mark, 0) << action;
        EXPECT_EQ(m.value.to_double(), before.value.to_double());
        EXPECT_EQ(m.tase2_data->validity, before.tase2_data->validity);
        Marked<ControlReceived> o = control("ORDER", Value(1), 1.0);
        pass(*c, o);
        EXPECT_EQ(o.mark, 0) << action;
        const json s = c->state(2.0);
        EXPECT_EQ(count(s, "verified"), 2) << action;
        for (const char* k : {"rejected", "flagged", "not_flagged", "counted", "trusted", "lost_in_reset", "not_covered"}) EXPECT_EQ(count(s, k), 0) << action << " " << k;
    }
}

TEST(IntegrityCheck, WhatEachActionDoesWithANonCredibleMessage) {
    // drop: lost at the element
    auto drop = check({});
    Marked<MeasurementReceived> dropped = at("A", 1.0, mark::kNonCredible);
    pass(*drop, dropped);
    EXPECT_EQ(dropped.mark, mark::kNonCredible | mark::kLost);
    EXPECT_EQ(count(drop->state(2.0), "rejected"), 1);
    // flag: delivered invalid; without quality information it is left as it came and counted under not_flagged
    auto flag = check({{"action", "flag"}});
    Marked<MeasurementReceived> flagged = at("A", 1.0, mark::kNonCredible);
    pass(*flag, flagged);
    EXPECT_EQ(flagged.mark, mark::kNonCredible | mark::kFlagged);
    EXPECT_EQ(flagged.tase2_data->validity, tase2::QUALITY_VALIDITY_INVALID);
    EXPECT_EQ(flagged.value.to_double(), 10.0);
    Marked<MeasurementReceived> bare = at("B", 1.0, mark::kNonCredible, {0, 1, 2}, std::nullopt, std::nullopt);
    pass(*flag, bare);
    EXPECT_EQ(bare.mark, mark::kNonCredible);
    EXPECT_FALSE(bare.tase2_data);
    EXPECT_EQ(count(flag->state(2.0), "flagged"), 1);
    EXPECT_EQ(count(flag->state(2.0), "not_flagged"), 1);
    // count: delivered as it came
    auto counter = check({{"action", "count"}});
    Marked<MeasurementReceived> counted = at("A", 1.0, mark::kNonCredible);
    pass(*counter, counted);
    EXPECT_EQ(counted.mark, mark::kNonCredible);
    EXPECT_EQ(counted.tase2_data->validity, tase2::QUALITY_VALIDITY_GOOD);
    EXPECT_EQ(count(counter->state(2.0), "counted"), 1);
    // trust: the element does not verify, the message goes on as a credible one
    auto trust = check({{"action", "trust"}});
    Marked<MeasurementReceived> trusted = at("A", 1.0, mark::kNonCredible | mark::kFlagged);
    pass(*trust, trusted);
    EXPECT_EQ(trusted.mark, 0);
    EXPECT_EQ(count(trust->state(2.0), "trusted"), 1);
    // The reserved mark of an injected message is left alone
    Marked<MeasurementReceived> forged = at("F", 1.0, mark::kForged);
    pass(*drop, forged);
    EXPECT_EQ(forged.mark, mark::kForged);
}

TEST(IntegrityCheck, ItActsOnTheMessagesItCoversOnly) {
    auto c = check({{"kinds", {"control"}}, {"topics", {"HMI"}}});
    Marked<MeasurementReceived> value = at("A", 1.0, mark::kNonCredible);
    pass(*c, value);
    EXPECT_EQ(value.mark, mark::kNonCredible);  // a measurement: not covered, passes as it came
    Marked<ControlReceived> order = control("ORDER", Value(1), 1.0);
    order.mark = mark::kNonCredible;
    pass(*c, order);
    EXPECT_EQ(order.mark, mark::kNonCredible | mark::kLost);
    // The general interrogation is not covered
    auto every = check({});
    Marked<ControlReceived> gi = control("GI", Value(1), 1.0);
    gi.tase2_data = tagged(tase2::SignalisationType::CG);
    gi.mark = mark::kNonCredible;
    pass(*every, gi);
    EXPECT_EQ(gi.mark, mark::kNonCredible);
    EXPECT_EQ(count(every->state(2.0), "not_covered"), 1);
    EXPECT_EQ(count(c->state(2.0), "not_covered"), 1);
    EXPECT_EQ(count(c->state(2.0), "rejected"), 1);
    // Signals and share
    auto some = check({{"signals", {"B*"}}});
    Marked<MeasurementReceived> a = at("A1", 1.0, mark::kNonCredible), b = at("B1", 1.0, mark::kNonCredible);
    pass(*some, a);
    pass(*some, b);
    EXPECT_EQ(a.mark, mark::kNonCredible);
    EXPECT_EQ(b.mark, mark::kNonCredible | mark::kLost);
    auto half = check({{"share", 0.5}, {"selection_seed", 3}});
    int lost = 0;
    for (int i = 0; i < 400; i++) {
        Marked<MeasurementReceived> m = at("S" + std::to_string(i), 1.0, mark::kNonCredible);
        pass(*half, m);
        lost += (m.mark & mark::kLost) != 0;
    }
    EXPECT_GT(lost, 150);
    EXPECT_LT(lost, 250);
}

TEST(IntegrityCheck, AWrongDescriptionIsRefusedWithWhatToWrite) {
    const auto refused = [](const json& parameters, const std::string& must_say) {
        json config = {{"type", "integrity_check"}};
        config.update(parameters);
        const std::string what = refusal(config);
        EXPECT_NE(what.find(must_say), std::string::npos) << config.dump() << " refused with: " << what;
        EXPECT_EQ(what.rfind("Corruption function 'integrity_check': ", 0), 0u) << what;
    };
    refused({{"action", "reject"}}, "'action' must be \"drop\", \"flag\", \"count\" or \"trust\"");
    refused({{"action", "flag"}, {"session_reset", 5}}, "'session_reset' goes with \"action\": \"drop\"");
    refused({{"session_reset", -1}}, "'session_reset' must be a number of seconds, 0 or more");
    refused({{"session_reset", "5"}}, "'session_reset' must be a number of seconds");
    refused({{"start", 10}}, "'start' is not taken: the check has no time window");
    refused({{"duration", 10}}, "'duration' is not taken");
    refused({{"credibility", "non_credible"}}, "unknown parameter 'credibility'");
    refused({{"kinds", {"breaker"}}}, "unknown kind 'breaker'");
    refused({{"kinds", json::array()}}, "'kinds' must not be empty");
    refused({{"share", 0}}, "'share' must be in ]0, 1]");
    refused({{"signals", "A"}}, "'signals' must be a list");
    EXPECT_EQ(refusal({{"type", "integrity_check"}}), "");
    EXPECT_EQ(refusal({{"type", "integrity_check"}, {"action", "drop"}, {"kinds", {"control"}}, {"session_reset", 5}}), "");
}

// session_reset: after a rejection, every covered message from the same neighbour that leaves within the time is lost
TEST(IntegrityCheck, AResetLosesTheMessagesOfTheNeighbourThatLeaveWithinItsTime) {
    auto c = check({{"session_reset", 5.0}, {"kinds", {"analogue", "status"}}}, 1, false);  // on node 1
    const std::vector<graaf::vertex_id_t> from_0 = {0, 1, 2}, from_3 = {3, 1, 2};
    Marked<MeasurementReceived> early = at("E", 9.0, 0, from_0);
    pass(*c, early);
    EXPECT_EQ(early.mark, 0);
    Marked<MeasurementReceived> rejected = at("R", 10.0, mark::kNonCredible, from_0);
    pass(*c, rejected);
    EXPECT_EQ(rejected.mark & mark::kLost, mark::kLost);
    // Sent after the rejected one but leaving before it (a stochastic delay): not lost
    Marked<MeasurementReceived> overtaking = at("O", 9.8, 0, from_0, 9.9);
    pass(*c, overtaking);
    EXPECT_EQ(overtaking.mark, 0);
    // Credible or not, from the same neighbour, within 5 s: lost in the reset; a non-credible one does not extend it
    Marked<MeasurementReceived> within = at("W", 12.0, 0, from_0);
    pass(*c, within);
    EXPECT_EQ(within.mark, mark::kLost | mark::kLostInReset);
    Marked<MeasurementReceived> marked_within = at("M", 14.0, mark::kNonCredible, from_0);
    pass(*c, marked_within);
    EXPECT_EQ(marked_within.mark, mark::kNonCredible | mark::kLost | mark::kLostInReset);
    // A command is not covered: it passes
    Marked<ControlReceived> order = control("ORDER", Value(1), 12.0);
    order.path = from_0;
    pass(*c, order);
    EXPECT_EQ(order.mark, 0);
    // Another neighbour is not touched
    Marked<MeasurementReceived> other = at("X", 12.0, 0, from_3);
    pass(*c, other);
    EXPECT_EQ(other.mark, 0);
    json s = c->state(12.0);
    ASSERT_EQ(s.at("resets").size(), 1u);
    EXPECT_EQ(s.at("resets").at(0).at("neighbour"), 0);
    EXPECT_DOUBLE_EQ(s.at("resets").at(0).at("to").get<double>(), 15.0);
    EXPECT_DOUBLE_EQ(s.at("resets").at(0).at("time_left").get<double>(), 3.0);
    // At the end of the reset (15.0, not part of it) messages pass again
    Marked<MeasurementReceived> after = at("A", 15.0, 0, from_0);
    pass(*c, after);
    EXPECT_EQ(after.mark, 0);
    s = c->state(15.0);
    EXPECT_EQ(count(s, "rejected"), 1);
    EXPECT_EQ(count(s, "lost_in_reset"), 2);
    EXPECT_EQ(count(s, "verified"), 8);
    EXPECT_TRUE(s.at("resets").empty());
}

TEST(IntegrityCheck, RejectionsThatMeetJoinTheirResetsAndALinkHasOneNeighbour) {
    auto c = check({{"session_reset", 2.0}}, 4, true);  // on a link from vertex 4: every message comes from it
    Marked<MeasurementReceived> first = at("R1", 10.0, mark::kNonCredible, {9, 8});
    pass(*c, first);
    // A non-credible message that leaves after the end of the first reset starts another one; one that leaves within
    // it is lost in it
    Marked<MeasurementReceived> in_first = at("R2", 11.0, mark::kNonCredible, {7, 6});
    pass(*c, in_first);
    EXPECT_EQ(in_first.mark & mark::kLostInReset, mark::kLostInReset);
    Marked<MeasurementReceived> second = at("R3", 12.0, mark::kNonCredible);
    pass(*c, second);
    EXPECT_EQ(second.mark, mark::kNonCredible | mark::kLost);  // 12.0 is the end of the first reset: a rejection
    json s = c->state(12.0);
    ASSERT_EQ(s.at("resets").size(), 1u);  // [10, 12) and [12, 14) meet: one reset [10, 14)
    EXPECT_DOUBLE_EQ(s.at("resets").at(0).at("from").get<double>(), 10.0);
    EXPECT_DOUBLE_EQ(s.at("resets").at(0).at("to").get<double>(), 14.0);
    EXPECT_EQ(s.at("resets").at(0).at("neighbour"), 4);
    Marked<MeasurementReceived> later = at("L", 13.9);
    pass(*c, later);
    EXPECT_EQ(later.mark, mark::kLost | mark::kLostInReset);
    EXPECT_EQ(count(c->state(14.0), "rejected"), 2);
    EXPECT_EQ(count(c->state(14.0), "lost_in_reset"), 2);
}

TEST(IntegrityCheck, ADumpInTheMiddleOfAResetKeepsIt) {
    auto first = std::dynamic_pointer_cast<ifm::IntegrityCheckFunction>(check({{"session_reset", 5.0}, {"share", 0.7}}));
    ASSERT_TRUE(first);
    auto straight = check({{"session_reset", 5.0}, {"share", 0.7}});
    std::vector<Marked<MeasurementReceived>> messages;
    for (int i = 0; i < 60; i++) messages.push_back(at("S" + std::to_string(i % 9), 0.5 * i, i % 11 == 4 ? mark::kNonCredible : 0));
    std::vector<uint8_t> expected, resumed;
    for (auto m : messages) {
        pass(*straight, m);
        expected.push_back(m.mark);
    }
    for (size_t i = 0; i < 25; i++) {
        auto m = messages[i];
        pass(*first, m);
        resumed.push_back(m.mark);
    }
    ASSERT_FALSE(first->resets().empty());  // dumped while a reset is in progress
    auto second = loadFromString<ifm::IntegrityCheckFunction>(saveToString(*first));
    for (size_t i = 25; i < messages.size(); i++) {
        auto m = messages[i];
        pass(second, m);
        resumed.push_back(m.mark);
    }
    EXPECT_EQ(resumed, expected);
    EXPECT_EQ(second.state(30.0), straight->state(30.0));
}

// On a node, in a network: the neighbour is the node a message comes from
TEST_F(Network, ACheckOnTheGatewayResetsTheSessionOfOneSubstation) {
    nodeCommand("GW", {{"corruption_functions", {{{"type", "integrity_check"}, {"session_reset", 2.0}}}}});
    at(1.0);
    send("RTU_1", "A", 1.0, mark::kNonCredible);
    send("RTU_2", "B", 2.0);
    at(1.5);
    send("RTU_1", "C", 3.0);
    send("RTU_2", "D", 4.0);
    at(2.0);
    json state = graph_->getNodeState("GW").at("corruption_functions").at(0);
    ASSERT_EQ(state.at("resets").size(), 1u);
    EXPECT_EQ(state.at("resets").at(0).at("neighbour"), "RTU_1");
    EXPECT_NEAR(state.at("resets").at(0).at("time_left").get<double>(), 1.05, 1e-9);
    at(3.1);
    send("RTU_1", "E", 5.0);
    at(4.0);
    std::vector<std::string> ids;
    for (const auto& d : received()) ids.push_back(d.id);
    EXPECT_EQ(ids, (std::vector<std::string>{"B", "D", "E"}));
    state = graph_->getNodeState("GW").at("corruption_functions").at(0);
    EXPECT_EQ(count(state, "rejected"), 1);
    EXPECT_EQ(count(state, "lost_in_reset"), 1);
    EXPECT_EQ(count(state, "verified"), 5);
    EXPECT_TRUE(state.at("resets").empty());
    // The queue after the check saw only the messages it let go
    EXPECT_EQ(graph_->getLinkState("GW", "SCADA").at("delay_function").at("served"), 3);
}

TEST_F(Network, ANonCredibleMessageThatTheCheckFlagsReachesTheScadaInvalidAndMarked) {
    nodeCommand("SCADA", {{"corruption_functions", {rangeCheck("count", 1000.0), {{"type", "integrity_check"}, {"action", "flag"}}}}});
    at(1.0);
    send("RTU_1", "A", 1.0, mark::kNonCredible);
    send("RTU_1", "B", 2.0);
    at(2.0);
    const auto got = received();
    ASSERT_EQ(got.size(), 2u);
    EXPECT_TRUE(got[0].invalid);
    EXPECT_EQ(got[0].mark, mark::kNonCredible | mark::kFlagged);
    EXPECT_FALSE(got[1].invalid);
    EXPECT_EQ(got[1].mark, 0);
}

// --- The integrity record ------------------------------------------------------------------------------------------------

namespace {

MeasurementReceived sentAt(const std::string& topic, const std::string& destination, double sent) {
    MeasurementReceived m = measurement("X", Value(1.0), sent, tagged(TM), topic);
    m.destination = destination;
    return m;
}

json rows(const json& reply, size_t entry = 0) { return reply.at("sources").at(entry).at("seconds"); }

}  // namespace

// A pair with nothing to show in the seconds asked is neither returned nor counted as omitted, before the reply is full
// and after: only the pairs that the reply would have shown are omitted
TEST(IntegrityRecord, OnlyThePairsWithSomethingToShowAreCountedAsOmitted) {
    IntegrityRecord record;
    for (int t = 10; t <= 20; t++) {
        record.lost(sentAt("A", "SCADA", t + 0.5), mark::kNonCredible | mark::kLost, "E");
        record.lost(sentAt("C", "SCADA", t + 0.5), mark::kNonCredible | mark::kLost, "E");
        record.lost(sentAt("D", "SCADA", t + 0.5), mark::kLost, "E");  // seconds without a count
    }
    record.lost(sentAt("B", "SCADA", 1.5), mark::kNonCredible | mark::kLost, "E");  // before the seconds asked
    record.lost(sentAt("E", "SCADA", 12.5), mark::kNonCredible | mark::kLost, "E");
    const auto sources = [](const json& reply) {
        std::vector<std::string> names;
        for (const json& entry : reply.at("sources")) names.push_back(entry.at("source").get<std::string>());
        return names;
    };
    // Everything asked from second 5: A, C and E
    const json all = record.reply(30.0, {}, 5, std::nullopt, 500);
    EXPECT_EQ(sources(all), (std::vector<std::string>{"A", "C", "E"}));
    EXPECT_EQ(all.at("omitted"), 0);
    // One pair at most: A is returned, C and E are omitted, B and D are neither
    const json one = record.reply(30.0, {}, 5, std::nullopt, 1);
    EXPECT_EQ(sources(one), (std::vector<std::string>{"A"}));
    EXPECT_EQ(one.at("omitted"), 2);
    // The same with the sources named, in another order
    const json named = record.reply(30.0, {"D", "B", "C", "A", "E"}, 5, std::nullopt, 1);
    EXPECT_EQ(sources(named).size(), 1u);
    EXPECT_EQ(named.at("omitted"), 2);
    // A reply too small for the first pair: the three pairs with something to show are omitted
    const json none = record.reply(30.0, {}, 5, std::nullopt, 500, 10);
    EXPECT_TRUE(none.at("sources").empty());
    EXPECT_EQ(none.at("omitted"), 3);
    // One second: E has nothing in second 13
    const json second = record.reply(30.0, {}, 13, 13, 1);
    EXPECT_EQ(sources(second), (std::vector<std::string>{"A"}));
    EXPECT_EQ(second.at("omitted"), 1);
}

TEST(IntegrityRecord, ItCountsPerPairAndPerSecondWhatBecameOfTheMarkedMessages) {
    IntegrityRecord record;
    record.delivered(sentAt("substation_1", "SCADA", 112.2), 0);
    EXPECT_TRUE(record.empty());  // a message without a mark is not recorded
    record.lost(sentAt("substation_1", "SCADA", 112.2), mark::kNonCredible | mark::kLost, "ARP_1");
    record.lost(sentAt("substation_1", "SCADA", 112.7), mark::kNonCredible | mark::kLost, "ARP_1");
    record.lost(sentAt("substation_1", "SCADA", 112.9), mark::kNonCredible | mark::kLost, "GW -> SCADA");
    record.lost(sentAt("substation_1", "SCADA", 113.0), mark::kLost | mark::kLostInReset, "ARP_1");
    record.lost(sentAt("substation_1", "SCADA", 113.5), mark::kNonCredible | mark::kLost | mark::kLostInReset, "ARP_1");
    record.delivered(sentAt("substation_1", "SCADA", 114.0), mark::kNonCredible);
    record.delivered(sentAt("substation_1", "SCADA", 114.0), mark::kNonCredible | mark::kFlagged);
    record.delivered(sentAt("substation_2", "SCADA", 114.5), mark::kNonCredible);
    record.lost(sentAt("substation_2", "RTU", 115.0), mark::kForged | mark::kLost, "ARP_2");
    record.delivered(sentAt("substation_2", "RTU", 115.0), mark::kForged);
    // A forged message is not a message of the source: non-credible, lost in a reset or flagged, it is counted as
    // forged only, and names no element
    record.lost(sentAt("substation_3", "SCADA", 115.1), mark::kForged | mark::kNonCredible | mark::kLost, "ARP_2");
    record.lost(sentAt("substation_3", "SCADA", 115.2), mark::kForged | mark::kLost | mark::kLostInReset, "ARP_2");
    record.lost(sentAt("substation_3", "SCADA", 115.3), mark::kForged | mark::kNonCredible | mark::kLost | mark::kLostInReset, "ARP_2");
    record.delivered(sentAt("substation_3", "SCADA", 115.4), mark::kForged | mark::kNonCredible);
    record.delivered(sentAt("substation_3", "SCADA", 115.5), mark::kForged | mark::kNonCredible | mark::kFlagged);
    EXPECT_EQ(record.pairs(), 4u);

    const json all = record.reply(116.0, {}, std::nullopt, std::nullopt, 500);
    EXPECT_EQ(all.at("from"), 115 - 119);
    EXPECT_EQ(all.at("to"), 115);
    EXPECT_EQ(all.at("overflow"), 0);
    EXPECT_EQ(all.at("omitted"), 0);
    ASSERT_EQ(all.at("sources").size(), 4u);  // in the order of the pairs: (source, destination)
    EXPECT_EQ(all.at("sources").at(0).at("source"), "substation_1");
    EXPECT_EQ(all.at("sources").at(0).at("destination"), "SCADA");
    //                       second rej flag deliv reset f_rej f_deliv
    EXPECT_EQ(rows(all, 0), json::parse("[[112, 3, 0, 0, 0, 0, 0], [113, 0, 0, 0, 2, 0, 0], [114, 0, 1, 2, 0, 0, 0]]"));
    // The elements of the rejections and of the losses in a reset
    EXPECT_EQ(all.at("sources").at(0).at("rejected_at"), json::parse(R"({"ARP_1": 4, "GW -> SCADA": 1})"));
    EXPECT_EQ(all.at("sources").at(1).at("destination"), "RTU");
    EXPECT_EQ(rows(all, 1), json::parse("[[115, 0, 0, 0, 0, 1, 1]]"));
    EXPECT_EQ(all.at("sources").at(1).at("rejected_at"), json::object());
    EXPECT_EQ(rows(all, 2), json::parse("[[114, 0, 0, 1, 0, 0, 0]]"));
    EXPECT_EQ(all.at("sources").at(3).at("source"), "substation_3");
    EXPECT_EQ(rows(all, 3), json::parse("[[115, 0, 0, 0, 0, 3, 2]]"));
    EXPECT_EQ(all.at("sources").at(3).at("rejected_at"), json::object());

    // Asked by source and by seconds, both ends included
    const json some = record.reply(116.0, {"substation_1"}, 113, 114, 500);
    ASSERT_EQ(some.at("sources").size(), 1u);
    EXPECT_EQ(rows(some), json::parse("[[113, 0, 0, 0, 2, 0, 0], [114, 0, 1, 2, 0, 0, 0]]"));
    EXPECT_EQ(some.at("sources").at(0).at("rejected_at"), json::parse(R"({"ARP_1": 2})"));
    EXPECT_TRUE(record.reply(116.0, {"substation_9"}, std::nullopt, std::nullopt, 500).at("sources").empty());
    // At most so many pairs: the others are counted
    const json bounded = record.reply(116.0, {}, std::nullopt, std::nullopt, 2);
    EXPECT_EQ(bounded.at("sources").size(), 2u);
    EXPECT_EQ(bounded.at("omitted"), 2);
}

TEST(IntegrityRecord, ItKeepsTheLast120SecondsAFewElementsPerSecondAndABoundedNumberOfPairs) {
    IntegrityRecord record;
    for (int t = 0; t < 300; t++) record.lost(sentAt("s", "SCADA", t + 0.5), mark::kNonCredible | mark::kLost, "E");
    json reply = record.reply(300.0, {}, std::nullopt, std::nullopt, 500);
    EXPECT_EQ(reply.at("from"), 180);
    EXPECT_EQ(reply.at("to"), 299);
    EXPECT_EQ(rows(reply).size(), 120u);
    EXPECT_EQ(rows(reply).at(0).at(0), 180);
    // A message older than the window is not recorded
    record.lost(sentAt("s", "SCADA", 10.0), mark::kNonCredible | mark::kLost, "E");
    EXPECT_EQ(rows(record.reply(300.0, {}, 0, 400, 500)).size(), 120u);
    // Elements of one second: the first three by name, the others together
    for (const char* e : {"A", "B", "C", "D", "E", "A"}) record.lost(sentAt("t", "SCADA", 299.0), mark::kNonCredible | mark::kLost, e);
    reply = record.reply(300.0, {"t"}, std::nullopt, std::nullopt, 500);
    EXPECT_EQ(reply.at("sources").at(0).at("rejected_at"), json::parse(R"j({"A": 2, "B": 1, "C": 1, "(other elements)": 2})j"));
    // Pairs beyond the bound: counted under overflow
    IntegrityRecord many;
    for (size_t i = 0; i < IntegrityRecord::kMaxPairs + 5; i++) many.delivered(sentAt("s" + std::to_string(i), "SCADA", 1.0), mark::kNonCredible);
    EXPECT_EQ(many.pairs(), IntegrityRecord::kMaxPairs);
    EXPECT_EQ(many.overflow(), 5u);
    many.delivered(sentAt("s0", "SCADA", 1.0), mark::kNonCredible);  // a pair kept is still counted
    EXPECT_EQ(many.overflow(), 5u);
}

TEST_F(Network, TheRecordCountsWhatTheChecksDidAndOnlyMarkedMessagesTouchIt) {
    for (int i = 0; i < 20; i++) send("RTU_1", "U" + std::to_string(i), 1.0);
    at(1.0);
    EXPECT_EQ(graph_->integrityRecord(), nullptr);  // no marked message: no record
    nodeCommand("GW", {{"corruption_functions", {{{"type", "integrity_check"}, {"session_reset", 2.0}}}}});
    nodeCommand("SCADA", {{"corruption_functions", {{{"type", "integrity_check"}, {"action", "flag"}}}}});
    at(10.0);
    send("RTU_1", "A", 1.0, mark::kNonCredible);  // rejected at GW
    send("RTU_1", "B", 1.0);                      // lost in the reset
    send("RTU_2", "C", 1.0);                      // delivered
    at(20.3);
    send("RTU_2", "D", 1.0, mark::kNonCredible);  // rejected at GW
    // The check of the GW now trusts: D2 reaches the SCADA, which flags it
    nodeCommand("GW", {{"corruption_functions", {{{"type", "integrity_check"}, {"action", "trust"}}}}});
    nodeCommand("SCADA", {{"corruption_functions", json::array()}});
    send("RTU_2", "D2", 1.0, mark::kNonCredible);
    at(21.0);
    ASSERT_NE(graph_->integrityRecord(), nullptr);
    json reply = graph_->integrityRecord()->reply(21.0, {}, std::nullopt, std::nullopt, 500);
    ASSERT_EQ(reply.at("sources").size(), 2u);
    EXPECT_EQ(reply.at("sources").at(0).at("source"), "RTU_1");
    EXPECT_EQ(rows(reply, 0), json::parse("[[10, 1, 0, 0, 1, 0, 0]]"));
    EXPECT_EQ(reply.at("sources").at(0).at("rejected_at"), json::parse(R"({"GW": 2})"));  // the rejection and the loss in its reset
    EXPECT_EQ(rows(reply, 1), json::parse("[[20, 1, 0, 0, 0, 0, 0]]"));  // D2 trusted: delivered as credible, not recorded

    // Flagged at the SCADA, delivered with its mark; through a dump
    nodeCommand("GW", {{"corruption_functions", json::array()}});
    nodeCommand("SCADA", {{"corruption_functions", {{{"type", "integrity_check"}, {"action", "flag"}}}}});
    send("RTU_2", "E", 1.0, mark::kNonCredible);
    restore(dump(), 21.0);
    at(22.0);
    reply = graph_->integrityRecord()->reply(22.0, {"RTU_2"}, 21, 21, 500);
    EXPECT_EQ(rows(reply), json::parse("[[21, 0, 1, 1, 0, 0, 0]]"));
    EXPECT_EQ(rows(graph_->integrityRecord()->reply(22.0, {"RTU_2"}, std::nullopt, std::nullopt, 500)),
              json::parse("[[20, 1, 0, 0, 0, 0, 0], [21, 0, 1, 1, 0, 0, 0]]"));
}

TEST_F(Network, ADumpWithoutMarkedMessagesHasNoRecordAndOneWithMarkedMessagesKeepsIt) {
    // The bytes that open the record at the end of a dump
    const std::string tag("\x01\x00" "drocer", 8);
    nodeCommand("GW", {{"corruption_functions", {{{"type", "integrity_check"}}}}});
    for (int i = 0; i < 5; i++) send("RTU_1", "U" + std::to_string(i), 1.0);
    at(1.0);
    const std::string first = dump();
    EXPECT_EQ(first.find(tag), std::string::npos);
    restore(first, 1.0);
    EXPECT_EQ(graph_->integrityRecord(), nullptr);
    // With a record: it is written at the end, and read back
    send("RTU_1", "A", 1.0, mark::kNonCredible);
    at(2.0);
    const std::string second = dump();
    const size_t at_tag = second.rfind(tag);
    ASSERT_NE(at_tag, std::string::npos);
    const json before = graph_->integrityRecord()->reply(2.0, {}, std::nullopt, std::nullopt, 500);
    restore(second, 2.0);
    ASSERT_NE(graph_->integrityRecord(), nullptr);
    EXPECT_EQ(graph_->integrityRecord()->reply(2.0, {}, std::nullopt, std::nullopt, 500), before);
    EXPECT_EQ(rows(before), json::parse("[[1, 1, 0, 0, 0, 0, 0]]"));
    // Anything else after the graph is refused
    std::string wrong = second.substr(0, at_tag) + std::string(8, '\x07');
    EXPECT_THROW(restore(wrong, 2.0), std::runtime_error);
}

// --- The example and the schema --------------------------------------------------------------------------------------

// docs/orchestrator/examples/4Bus/scenarios_integrity_check.json: a non-credible bias on the link of substation 1 is
// rejected by the check of ARP_1, which resets the session of substation 1 for 5 s; the non-credible messages of the
// reset are lost in it, and the first one after it is rejected again. The credible drift of substation 2 passes. From
// t = 70 for 10 s, a forged non-credible voltage of bus 2 leaves substation 2 every two seconds (ForgedMessages.h): the
// check rejects the one of 70 and the one of 76, and each rejection resets the session of substation 2, whose genuine
// messages are lost in it (70 to 74, 76 to 80), as are the forged ones of 72, 74 and 78
TEST_F(Network, TheExampleOfTheIntegrityCheck) {
    std::ifstream file(std::string(IFM_EXAMPLES_DIR) + "/scenarios_integrity_check.json");
    ASSERT_TRUE(file.good());
    const json scenario = json::parse(file);
    graph_ = std::make_unique<NetworkGraph>(std::filesystem::path(IFM_EXAMPLES_DIR) / "cyber_config.json", "SCADA", std::nullopt, 20261216);
    observe();
    size_t next = 0;
    std::map<std::string, std::vector<int>> delivered_seconds;
    for (int second = 0; second <= 100; second++) {
        while (next < scenario.size() && scenario[next].at("t_start").get<double>() <= second) {
            at(scenario[next].at("t_start").get<double>());
            const json characteristics = {{"corruption_functions", scenario[next].at("corruption_functions")}};
            for (const auto& link : scenario[next].at("links")) linkCommand(link.at("from"), link.at("to"), characteristics);
            for (const auto& node : scenario[next].at("nodes")) nodeCommand(node, characteristics);
            next++;
        }
        at(second + 0.25);
        for (int k = 1; k <= 4; k++) send("substation_" + std::to_string(k), "NETWORK_B" + std::to_string(k) + "_U_value", 225.0);
        at(second + 0.5);
        for (const auto& d : received()) {
            delivered_seconds[d.id].push_back(second);
            EXPECT_EQ(d.mark, 0) << d.id << " at " << second;
        }
    }
    std::vector<int> b1;
    for (int s = 0; s <= 100; s++)
        if (s < 30 || s >= 60) b1.push_back(s);  // rejected at 30, 35, ..., 55, lost in the resets between, until 60.35
    EXPECT_EQ(delivered_seconds["NETWORK_B1_U_value"], b1);
    std::vector<int> b2;
    for (int s = 0; s <= 100; s++)
        if (s < 70 || s == 75 || s > 80) b2.push_back(s);
    EXPECT_EQ(delivered_seconds["NETWORK_B2_U_value"], b2);
    for (int k = 3; k <= 4; k++) EXPECT_EQ(delivered_seconds["NETWORK_B" + std::to_string(k) + "_U_value"].size(), 101u) << k;
    const json check = graph_->getNodeState("ARP_1").at("corruption_functions").at(0);
    EXPECT_EQ(count(check, "rejected"), 6 + 2);
    EXPECT_EQ(count(check, "lost_in_reset"), 24 + 3 + 10);
    const json record = graph_->integrityRecord()->reply(now(), {"substation_1"}, 55, 64, 500);
    EXPECT_EQ(rows(record), json::parse("[[55, 1, 0, 0, 0, 0, 0], [56, 0, 0, 0, 1, 0, 0], [57, 0, 0, 0, 1, 0, 0], [58, 0, 0, 0, 1, 0, 0], [59, 0, 0, 0, 1, 0, 0]]"));
    EXPECT_EQ(record.at("sources").at(0).at("rejected_at"), json::parse(R"({"ARP_1": 5})"));  // 1 rejected, 4 lost in the reset
    // [second, rejected, flagged, delivered, lost_in_reset, forged_rejected, forged_delivered]: the genuine voltage of
    // each second is lost in a reset; the forged ones (70, 72, ..., 78) are counted as forged only, rejected by the
    // check (70, 76) or lost in the reset it started
    const json forged = graph_->integrityRecord()->reply(now(), {"substation_2"}, 70, 80, 500);
    EXPECT_EQ(rows(forged), json::parse("[[70, 0, 0, 0, 1, 1, 0], [71, 0, 0, 0, 1, 0, 0], [72, 0, 0, 0, 1, 1, 0], [73, 0, 0, 0, 1, 0, 0], "
                                        "[74, 0, 0, 0, 1, 1, 0], [76, 0, 0, 0, 1, 1, 0], [77, 0, 0, 0, 1, 0, 0], [78, 0, 0, 0, 1, 1, 0], "
                                        "[79, 0, 0, 0, 1, 0, 0], [80, 0, 0, 0, 1, 0, 0]]"));
    EXPECT_EQ(forged.at("sources").at(0).at("rejected_at"), json::parse(R"({"ARP_1": 10})"));
}

// Every example of the schema of the corruption functions is accepted by the model
TEST(Schema, EveryExampleOfACorruptionFunctionIsAccepted) {
    std::ifstream file(std::string(IFM_SCHEMAS_DIR) + "/corruption_function.json");
    ASSERT_TRUE(file.good());
    const json schema = json::parse(file);
    size_t examples = 0;
    bool check = false;
    for (const auto& entry : schema.at("oneOf")) {
        for (const auto& example : entry.value("examples", json::array())) {
            EXPECT_EQ(refusal(example), "") << example.dump();
            examples++;
            check = check || example.at("type") == "integrity_check";
        }
    }
    EXPECT_GE(examples, 20u);
    EXPECT_TRUE(check);
}

// --- Sweep: the integrity check against a reference written from the documentation ----------------------------------

namespace {

struct SweepCase {
    std::string action;  // drop, flag, count, trust
    bool marked;         // A and C non-credible, B and D credible; else all four credible
    bool on_queue;       // the check on the link GW -> SCADA (a queue), else on RTU_1 -> GW (a fixed delay)
    bool held;           // GW -> SCADA stalled from t = 10 to t = 13: the four messages are held, then released
    bool dumped;         // the model is dumped and restored at t = 12, while they are on their way or held
    bool backup;         // the checking link is carried by a backup path (a fixed delay of 0.2 s), its primary failed

    std::string name() const {
        return action + (marked ? " marked" : " credible") + (on_queue ? " on the queue" : " before the queue") + (held ? " held" : "") +
               (dumped ? " dumped" : "") + (backup ? " backup" : "");
    }
};

// What the documentation says a check does with a message: a credible one passes as it came; a non-credible one that
// it covers is lost ("drop"), delivered invalid and marked flagged ("flag"), delivered as it came ("count"), or
// delivered as a credible one ("trust")
struct Expected {
    bool delivered;
    uint8_t mark;
    bool invalid;
};

Expected reference(const std::string& action, bool non_credible) {
    if (!non_credible) return {true, 0, false};
    if (action == "drop") return {false, 0, false};
    if (action == "flag") return {true, static_cast<uint8_t>(mark::kNonCredible | mark::kFlagged), true};
    if (action == "count") return {true, mark::kNonCredible, false};
    return {true, 0, false};  // trust
}

}  // namespace

TEST_F(Network, SweepOfTheIntegrityCheckAgainstTheReference) {
    std::vector<SweepCase> cases;
    for (const char* action : {"drop", "flag", "count", "trust"})
        for (bool marked : {false, true})
            for (bool on_queue : {false, true})
                for (bool held : {false, true})
                    for (bool dumped : {false, true})
                        for (bool backup : {false, true}) cases.push_back({action, marked, on_queue, held, dumped, backup});
    // The delivery times of a run whose messages are all credible, per case without the action and the marks
    std::map<std::string, std::map<std::string, double>> credible_times;
    for (const SweepCase& c : cases) {
        SCOPED_TRACE(c.name());
        graph_.reset();
        marks_.clear();
        delivered_.clear();
        start(0.0);
        graph_ = std::make_unique<NetworkGraph>(dir_ / "cyber_config.json", "SCADA", std::nullopt, 20261216);
        observe();
        const std::string from = c.on_queue ? "GW" : "RTU_1";
        const std::string to = c.on_queue ? "SCADA" : "GW";
        if (c.backup) linkCommand(from, to, {{"backup", {{"switchover", 0.0}, {"delay_function", {{"type", "fixed"}, {"delay", 0.2}}}}}});
        linkCommand(from, to, {{"corruption_functions", {{{"type", "integrity_check"}, {"action", c.action}}}}});
        at(5.0);
        if (c.backup) linkCommand(from, to, {{"drop_function", pattern("failure")}});
        at(10.0);
        if (c.held) linkCommand("GW", "SCADA", {{"delay_function", pattern("stall", {{"duration", 3.0}})}});
        const std::vector<std::string> ids = {"A", "B", "C", "D"};
        for (size_t i = 0; i < ids.size(); i++) {
            at(11.0 + 0.2 * static_cast<double>(i));
            const bool non_credible = c.marked && (i % 2 == 0);
            send("RTU_1", ids[i], 1.0 + static_cast<double>(i), non_credible ? mark::kNonCredible : 0);
        }
        at(12.0);
        if (c.dumped) restore(dump(), 12.0);
        at(20.0);

        // The reference
        std::vector<std::string> expected_ids;
        for (size_t i = 0; i < ids.size(); i++) {
            const Expected e = reference(c.action, c.marked && (i % 2 == 0));
            if (e.delivered) expected_ids.push_back(ids[i]);
        }
        const auto got = received();
        std::vector<std::string> got_ids;
        for (const auto& d : got) got_ids.push_back(d.id);
        EXPECT_EQ(got_ids, expected_ids);
        for (const auto& d : got) {
            const size_t i = static_cast<size_t>(d.id[0] - 'A');
            const Expected e = reference(c.action, c.marked && (i % 2 == 0));
            EXPECT_EQ(d.mark, e.mark) << d.id;
            EXPECT_EQ(d.invalid, e.invalid) << d.id;
            EXPECT_EQ(d.value, 1.0 + static_cast<double>(i)) << d.id;
            // A check never changes a time: a message delivered has the time it has when every message is credible,
            // unless a message lost before the queue no longer delays it there (four messages released at once)
            const std::string key = std::string(c.on_queue ? "q" : "l") + (c.held ? "h" : "") + (c.dumped ? "d" : "") + (c.backup ? "b" : "");
            if (!c.marked) {
                credible_times[key][d.id] = d.time_received;
            } else if (!(c.action == "drop" && !c.on_queue && c.held) && credible_times[key].count(d.id)) {
                EXPECT_EQ(d.time_received, credible_times[key][d.id]) << d.id;
            }
            // Held, the messages leave the stalled queue when it ends, not before
            if (c.held && !(c.backup && c.on_queue)) EXPECT_GE(d.time_received, 13.0) << d.id;
            if (c.held && c.backup && c.on_queue) EXPECT_LT(d.time_received, 13.0) << d.id;  // the backup carries them: not held
        }
        // The counters of the check
        const json state = graph_->getLinkState(from, to).at("corruption_functions").at(0);
        const int non_credible = c.marked ? 2 : 0;
        EXPECT_EQ(count(state, "verified"), 4);
        EXPECT_EQ(count(state, "rejected"), c.action == "drop" ? non_credible : 0);
        EXPECT_EQ(count(state, "flagged"), c.action == "flag" ? non_credible : 0);
        EXPECT_EQ(count(state, "counted"), c.action == "count" ? non_credible : 0);
        EXPECT_EQ(count(state, "trusted"), c.action == "trust" ? non_credible : 0);
        // The record: a rejected message at the element, a delivered one with its mark
        if (!c.marked || c.action == "trust") {
            EXPECT_TRUE(graph_->integrityRecord() == nullptr || graph_->integrityRecord()->reply(20.0, {}, std::nullopt, std::nullopt, 500).at("sources").empty());
        } else {
            ASSERT_NE(graph_->integrityRecord(), nullptr);
            const json row = rows(graph_->integrityRecord()->reply(20.0, {"RTU_1"}, std::nullopt, std::nullopt, 500)).at(0);
            EXPECT_EQ(row, json::array({11, c.action == "drop" ? 2 : 0, c.action == "flag" ? 2 : 0, c.action == "drop" ? 0 : 2, 0, 0, 0}));
        }
    }
    EXPECT_EQ(cases.size(), 128u);
}

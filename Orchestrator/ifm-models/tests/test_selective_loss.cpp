/*
Copyright (c) 2026, RTE (https://www.rte-france.com)
See AUTHORS.md
SPDX-License-Identifier: MPL-2.0
This file is part of Twin-CR, a platform for real-time cyber-physical
co-simulation of power systems.
*/

// Tests of the drop functions that decide from the message (DropFunction::applyTo), of the element that calls them,
// of the functions that wrap others (WindowedDrop, CombinedDrop), and of the selective loss: the drop function
// "selective" and the pattern "selective_loss". The registry and the models are linked in, and the core library for
// the elements.

#include "CommunicationLinks.h"
#include "ContingencyPatterns.h"
#include "FunctionRegistry.h"
#include "Information.h"
#include "SelectiveDrop.h"
#include "StochasticDropFunctions.h"
#include "Tase2.h"

#include <gtest/gtest.h>
#include <nlohmann/json.hpp>
#include <ser20/archives/binary.hpp>

#include <cmath>
#include <memory>
#include <sstream>
#include <string>
#include <vector>

using json = nlohmann::json;
using namespace ifm;

namespace {

/** A drop function that counts its calls. With 'by_message' it decides from the message: it loses the controls. */
class Probe : public DropFunction {
    public:
        explicit Probe(bool by_message, bool loses = false) : loses_(loses) { decides_from_message_ = by_message; }

        bool apply(double time_received) override {
            (void) time_received;
            by_time++;
            return loses_;
        }

        bool applyTo(const InformationReceived& info, bool is_control) override {
            by_message++;
            last_id = info.id;
            return is_control;
        }

        bool makesUnavailable() override { return false; }

        int by_time = 0;
        int by_message = 0;
        std::string last_id;

    private:
        bool loses_ = false;
};

/** A drop function that decides from the time only and does not override applyTo. */
class LosesAfter : public DropFunction {
    public:
        explicit LosesAfter(double t) : t_(t) {}
        bool apply(double time_received) override { return time_received >= t_; }
        bool makesUnavailable() override { return false; }

    private:
        double t_;
};

/** A link of the core given a drop function directly. */
struct TestLink : public CommunicationLink {
    explicit TestLink(std::shared_ptr<DropFunction> function) : CommunicationLink("SUBSTATION_1", "SCADA", "test") { drop_function_ = std::move(function); }
};

tase2::Tase2Extension extension(tase2::SignalisationType type) {
    return tase2::Tase2Extension("id", type, tase2::getDefaultCause(type), tase2::QUALITY_VALIDITY_GOOD, false);
}

MeasurementReceived measurement(const std::string& id, double t = 0.0, const std::string& topic = "substation_1",
                                tase2::SignalisationType type = tase2::SignalisationType::TM) {
    const Value value = type == tase2::SignalisationType::TS ? Value(true) : Value(1.0);
    return MeasurementReceived(MeasurementSent(id, value, t, "SCADA", {}, topic, extension(type)), t);
}

ControlReceived control(const std::string& id, double t = 0.0, const std::string& topic = "SCADA") {
    return ControlReceived(ControlSent(id, Value(true), t, "SUBSTATION_1", {}, topic, std::nullopt), t);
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

std::shared_ptr<DropFunction> makeDrop(const json& config, double now = 0.0, std::shared_ptr<DropFunction> replaced = nullptr, uint64_t seed = 42) {
    return DropFunctionRegistry::get().create(config, FunctionContext{seed, now, std::move(replaced)});
}

}  // namespace

// --- The element and the interface of a drop function -------------------------------------------------------------------

TEST(DropFromMessage, AnElementCallsAnOrdinaryFunctionOnceByTheTimeAlone) {
    auto probe = std::make_shared<Probe>(false);
    TestLink link(probe);
    auto m = measurement("U", 1.0);
    auto c = control("BREAKER", 2.0);
    EXPECT_FALSE(link.apply(m));
    EXPECT_FALSE(link.apply(c));
    EXPECT_EQ(probe->by_time, 2);
    EXPECT_EQ(probe->by_message, 0);
    EXPECT_FALSE(probe->decidesFromMessage());
}

TEST(DropFromMessage, AnElementGivesTheMessageAndItsKindToAFunctionThatDecidesFromIt) {
    auto probe = std::make_shared<Probe>(true);
    TestLink link(probe);
    auto m = measurement("U", 1.0);
    auto c = control("BREAKER", 2.0);
    EXPECT_FALSE(link.apply(m));  // a measurement passes
    EXPECT_EQ(probe->last_id, "U");
    EXPECT_TRUE(link.apply(c));   // a control is lost
    EXPECT_EQ(probe->last_id, "BREAKER");
    EXPECT_EQ(probe->by_message, 2);
    EXPECT_EQ(probe->by_time, 0);
    EXPECT_TRUE(probe->decidesFromMessage());
}

TEST(DropFromMessage, ByDefaultTheMessageGivesItsTime) {
    LosesAfter f(5.0);
    EXPECT_FALSE(f.decidesFromMessage());
    EXPECT_FALSE(f.applyTo(measurement("U", 4.0), false));
    EXPECT_TRUE(f.applyTo(measurement("U", 5.0), false));
    EXPECT_FALSE(f.drops(measurement("U", 4.0), false));
    EXPECT_TRUE(f.drops(control("B", 6.0), true));
}

TEST(DropFromMessage, AWindowOverOrdinaryFunctionsCallsThemByTheTime) {
    auto base = std::make_shared<Probe>(false);
    auto overlay = std::make_shared<Probe>(false);
    WindowedDrop windowed(base, overlay, 10.0, 20.0, "packet_loss", 0.0);
    EXPECT_FALSE(windowed.decidesFromMessage());
    windowed.drops(measurement("U", 5.0), false);
    windowed.drops(measurement("U", 15.0), false);
    EXPECT_EQ(base->by_time, 2);
    EXPECT_EQ(overlay->by_time, 1);  // in the window only
    EXPECT_EQ(base->by_message + overlay->by_message, 0);
}

TEST(DropFromMessage, AWindowGivesTheMessageToWhatDecidesFromItAndTheTimeToTheRest) {
    auto base = std::make_shared<Probe>(false);
    auto overlay = std::make_shared<Probe>(true);
    auto windowed = std::make_shared<WindowedDrop>(base, overlay, 10.0, 20.0, "selective_loss", 0.0);
    EXPECT_TRUE(windowed->decidesFromMessage());
    TestLink link(windowed);
    auto before_window = control("B", 5.0);
    auto in_window = control("B", 15.0);
    auto measured = measurement("U", 16.0);
    EXPECT_FALSE(link.apply(before_window));  // the overlay acts in its window only
    EXPECT_TRUE(link.apply(in_window));
    EXPECT_FALSE(link.apply(measured));
    EXPECT_EQ(base->by_time, 3);
    EXPECT_EQ(base->by_message, 0);
    EXPECT_EQ(overlay->by_message, 2);
    EXPECT_EQ(overlay->by_time, 0);

    // The same with the function that decides from the message as the base
    auto base2 = std::make_shared<Probe>(true);
    auto overlay2 = std::make_shared<Probe>(false, true);
    WindowedDrop windowed2(base2, overlay2, 10.0, 20.0, "failure", 0.0);
    EXPECT_TRUE(windowed2.decidesFromMessage());
    EXPECT_TRUE(windowed2.drops(control("B", 5.0), true));
    EXPECT_FALSE(windowed2.drops(measurement("U", 5.0), false));
    EXPECT_TRUE(windowed2.drops(measurement("U", 15.0), false));  // the overlay loses everything in its window
    EXPECT_EQ(base2->by_message, 3);
    EXPECT_EQ(overlay2->by_time, 1);

    // Without a base
    auto overlay3 = std::make_shared<Probe>(true);
    WindowedDrop alone(nullptr, overlay3, 0.0, 20.0, "selective_loss", 0.0);
    EXPECT_TRUE(alone.decidesFromMessage());
    EXPECT_TRUE(alone.drops(control("B", 1.0), true));
    EXPECT_FALSE(alone.drops(control("B", 21.0), true));
    EXPECT_EQ(overlay3->by_message, 1);
}

TEST(DropFromMessage, ACombinationGivesEachFunctionTheCallItTakes) {
    auto ordinary = std::make_shared<Probe>(false);
    auto selective = std::make_shared<Probe>(true);
    CombinedDrop combined({ordinary, selective});
    EXPECT_TRUE(combined.decidesFromMessage());
    EXPECT_TRUE(combined.drops(control("B", 1.0), true));
    EXPECT_FALSE(combined.drops(measurement("U", 2.0), false));
    EXPECT_EQ(ordinary->by_time, 2);
    EXPECT_EQ(ordinary->by_message, 0);
    EXPECT_EQ(selective->by_message, 2);
    EXPECT_EQ(selective->by_time, 0);

    auto a = std::make_shared<Probe>(false), b = std::make_shared<Probe>(false);
    CombinedDrop plain({a, b});
    EXPECT_FALSE(plain.decidesFromMessage());
    plain.drops(control("B", 1.0), true);
    EXPECT_EQ(a->by_time + b->by_time, 2);
}

TEST(DropFromMessage, AWindowOverACombinationReachesTheFunctionInside) {
    auto ordinary = std::make_shared<Probe>(false);
    auto selective = std::make_shared<Probe>(true);
    auto combined = std::make_shared<CombinedDrop>(std::vector<std::shared_ptr<DropFunction>>{ordinary, selective});
    auto overlay = std::make_shared<Probe>(false);
    WindowedDrop windowed(combined, overlay, 0.0, 10.0, "packet_loss", 0.0);
    EXPECT_TRUE(windowed.decidesFromMessage());
    EXPECT_TRUE(windowed.drops(control("B", 1.0), true));
    EXPECT_EQ(selective->by_message, 1);
    EXPECT_EQ(ordinary->by_time, 1);
    EXPECT_EQ(overlay->by_time, 1);
}

TEST(DropFromMessage, OrdinaryWrappersKeepTheirFlagThroughADump) {
    auto combined = makeDrop({{"type", "combined"}, {"functions", {{{"type", "random"}, {"value", 0.1}}, {{"type", "fixed"}, {"value", false}}}}});
    auto windowed = makeDrop({{"type", "pattern"}, {"pattern", "packet_loss"}, {"rate", 0.2}, {"duration", 10}}, 0.0, combined);
    ASSERT_FALSE(windowed->decidesFromMessage());
    auto restored = loadFromString<std::shared_ptr<DropFunction>>(saveToString(windowed));
    EXPECT_FALSE(restored->decidesFromMessage());
    for (int i = 0; i < 1000; i++) {
        const double t = i * 0.01;
        ASSERT_EQ(windowed->drops(measurement("U", t), false), restored->drops(measurement("U", t), false)) << "at " << t;
    }
}

// --- The drop function "selective" ---------------------------------------------------------------------------------------

namespace {

json selective(json parameters) {
    json f = {{"type", "selective"}};
    f.update(parameters);
    return f;
}

/** Whether the function loses a measurement of 'topic' and 'id' (an analogue one unless 'type' says otherwise). */
bool loses(DropFunction& f, const std::string& topic, const std::string& id, tase2::SignalisationType type = tase2::SignalisationType::TM, double t = 1.0) {
    return f.drops(measurement(id, t, topic, type), false);
}

bool losesControl(DropFunction& f, const std::string& topic, const std::string& id, double t = 1.0) {
    return f.drops(control(id, t, topic), true);
}

std::string refusal(const json& config) {
    try {
        makeDrop(config);
    } catch (const std::invalid_argument& e) {
        return e.what();
    }
    return "";
}

bool contains(const std::string& text, const std::string& part) {
    return text.find(part) != std::string::npos;
}

}  // namespace

TEST(Selective, IsRegisteredAndDecidesFromTheMessage) {
    auto f = makeDrop(selective({{"kinds", {"control"}}}));
    ASSERT_NE(std::dynamic_pointer_cast<SelectiveDrop>(f), nullptr);
    EXPECT_TRUE(f->decidesFromMessage());
    EXPECT_FALSE(f->makesUnavailable());
    EXPECT_FALSE(f->apply(1.0));  // without the message nothing is selected
}

TEST(Selective, ByTopics) {
    auto f = makeDrop(selective({{"topics", {"substation_1", "PL*"}}}));
    EXPECT_TRUE(loses(*f, "substation_1", "A"));
    EXPECT_TRUE(loses(*f, "PL7", "A"));
    EXPECT_TRUE(loses(*f, "PL", "A"));
    EXPECT_FALSE(loses(*f, "substation_10", "A"));
    EXPECT_FALSE(loses(*f, "XPL7", "A"));
    EXPECT_TRUE(losesControl(*f, "PL2", "B"));  // every kind by default
    EXPECT_TRUE(loses(*f, "PL2", "S", tase2::SignalisationType::TS));
}

TEST(Selective, BySignalsShortAndLongLists) {
    auto f = makeDrop(selective({{"signals", {"*_U_value", "BREAKER_1"}}}));
    EXPECT_TRUE(loses(*f, "any", "SUB1_U_value"));
    EXPECT_TRUE(loses(*f, "any", "BREAKER_1"));
    EXPECT_FALSE(loses(*f, "any", "SUB1_P_value"));
    EXPECT_FALSE(loses(*f, "any", "BREAKER_10"));

    // More than eight plain identifiers are looked up by hash
    json list = json::array();
    for (int k = 0; k < 20; k++) list.push_back("SIG_" + std::to_string(k));
    list.push_back("*_Q_value");
    auto g = makeDrop(selective({{"signals", list}}));
    for (int k = 0; k < 20; k++) EXPECT_TRUE(loses(*g, "any", "SIG_" + std::to_string(k))) << k;
    EXPECT_FALSE(loses(*g, "any", "SIG_20"));
    EXPECT_FALSE(loses(*g, "any", "SIG_1X"));
    EXPECT_TRUE(loses(*g, "any", "X_Q_value"));
}

TEST(Selective, ByKinds) {
    auto commands = makeDrop(selective({{"kinds", {"control"}}}));
    EXPECT_TRUE(losesControl(*commands, "SCADA", "BREAKER"));
    EXPECT_FALSE(loses(*commands, "s", "U"));
    EXPECT_FALSE(loses(*commands, "s", "S", tase2::SignalisationType::TS));

    auto states = makeDrop(selective({{"kinds", {"status"}}}));
    EXPECT_TRUE(loses(*states, "s", "S", tase2::SignalisationType::TS));
    EXPECT_FALSE(loses(*states, "s", "U"));
    EXPECT_FALSE(losesControl(*states, "SCADA", "BREAKER"));
    // A measurement without TASE.2 data: a boolean is a status, a real number an analogue
    MeasurementReceived plain_bool(MeasurementSent("S", Value(true), 1.0, "SCADA", {}, "s", std::nullopt), 1.0);
    MeasurementReceived plain_real(MeasurementSent("U", Value(2.0), 1.0, "SCADA", {}, "s", std::nullopt), 1.0);
    EXPECT_TRUE(states->drops(plain_bool, false));
    EXPECT_FALSE(states->drops(plain_real, false));

    auto measurements = makeDrop(selective({{"kinds", {"analogue", "status"}}}));
    EXPECT_TRUE(loses(*measurements, "s", "U"));
    EXPECT_TRUE(loses(*measurements, "s", "S", tase2::SignalisationType::TS));
    EXPECT_FALSE(losesControl(*measurements, "SCADA", "BREAKER"));
}

TEST(Selective, AMessageMustPassEverySelectorGiven) {
    auto f = makeDrop(selective({{"topics", {"substation_1"}}, {"signals", {"*_U_value"}}, {"kinds", {"analogue"}}}));
    EXPECT_TRUE(loses(*f, "substation_1", "A_U_value"));
    EXPECT_FALSE(loses(*f, "substation_2", "A_U_value"));                                    // topic
    EXPECT_FALSE(loses(*f, "substation_1", "A_P_value"));                                    // signal
    EXPECT_FALSE(loses(*f, "substation_1", "A_U_value", tase2::SignalisationType::TS));      // kind
    EXPECT_FALSE(losesControl(*f, "substation_1", "A_U_value"));                             // kind
}

TEST(Selective, TheGeneralInterrogationIsNeverSelected) {
    for (const json& config : {selective({{"topics", {"*"}}}), selective({{"kinds", {"analogue", "status", "control"}}}), selective({{"share", 1.0}})}) {
        auto f = makeDrop(config);
        EXPECT_FALSE(loses(*f, "substation_1", "CG", tase2::SignalisationType::CG)) << config.dump();
        ControlReceived cg(ControlSent("CG", Value(true), 1.0, "RTU", {}, "SCADA", extension(tase2::SignalisationType::CG)), 1.0);
        EXPECT_FALSE(f->drops(cg, true)) << config.dump();
        EXPECT_EQ(f->state(1.0).at("selected"), 0) << config.dump();
    }
}

TEST(Selective, AShareOfTheTopicsIsStableOverTheRunAndCloseToTheShare) {
    constexpr int kTopics = 4000;
    constexpr double kShare = 0.3;
    auto f = makeDrop(selective({{"share", kShare}}), 0.0, nullptr, 7);
    int lost_topics = 0;
    for (int k = 0; k < kTopics; k++) {
        const std::string topic = "substation_" + std::to_string(k);
        const bool first = loses(*f, topic, "A_P_value");
        // Every message of the topic, whatever its signal, its kind and its time, gets the same answer
        for (int m = 0; m < 5; m++) {
            ASSERT_EQ(loses(*f, topic, "S" + std::to_string(m), tase2::SignalisationType::TS, 10.0 * m), first) << topic;
            ASSERT_EQ(losesControl(*f, topic, "C" + std::to_string(m), 3.0 * m), first) << topic;
        }
        lost_topics += first ? 1 : 0;
    }
    const double sigma = std::sqrt(kShare * (1 - kShare) / kTopics);
    EXPECT_NEAR(static_cast<double>(lost_topics) / kTopics, kShare, 4 * sigma);
}

TEST(Selective, AShareOfTheSignalsIsDecidedByTheIdentifier) {
    constexpr int kSignals = 4000;
    constexpr double kShare = 0.6;
    auto f = makeDrop(selective({{"share", kShare}, {"per", "signal"}}), 0.0, nullptr, 9);
    int lost = 0;
    bool topics_differ = false;
    for (int k = 0; k < kSignals; k++) {
        const std::string id = "SIG_" + std::to_string(k);
        const bool first = loses(*f, "substation_1", id);
        ASSERT_EQ(loses(*f, "substation_2", id, tase2::SignalisationType::TM, 50.0), first) << id;  // the topic plays no part
        lost += first ? 1 : 0;
        if (k > 0 && first != loses(*f, "substation_1", "SIG_0")) topics_differ = true;
    }
    EXPECT_TRUE(topics_differ);  // signals of one topic are not all in or all out
    const double sigma = std::sqrt(kShare * (1 - kShare) / kSignals);
    EXPECT_NEAR(static_cast<double>(lost) / kSignals, kShare, 4 * sigma);
}

TEST(Selective, TheSameSelectionSeedChoosesTheSameSourcesOnTwoElements) {
    const auto chosen = [](const json& config, uint64_t seed) {
        auto f = makeDrop(config, 0.0, nullptr, seed);
        std::vector<bool> lost;
        for (int k = 0; k < 500; k++) lost.push_back(loses(*f, "substation_" + std::to_string(k), "A"));
        return lost;
    };
    const json with_seed = selective({{"share", 0.5}, {"selection_seed", 7}});
    EXPECT_EQ(chosen(with_seed, 1), chosen(with_seed, 2));
    const json without = selective({{"share", 0.5}});
    EXPECT_NE(chosen(without, 1), chosen(without, 2));
    EXPECT_NE(chosen(with_seed, 1), chosen(selective({{"share", 0.5}, {"selection_seed", 8}}), 1));
}

TEST(Selective, PerSignalItChoosesTheSignalsAnIntegrityFunctionWithTheSameSeedChooses) {
    auto drop = makeDrop(selective({{"share", 0.5}, {"per", "signal"}, {"selection_seed", 7}}), 0.0, nullptr, 1);
    auto bias = CorruptionFunctionRegistry::get().create({{"type", "bias"}, {"value", 1.0}, {"share", 0.5}, {"selection_seed", 7}}, FunctionContext{2, 0.0});
    for (int k = 0; k < 500; k++) {
        const std::string id = "SIG_" + std::to_string(k);
        auto m = measurement(id, 1.0);
        bias->apply(m);
        EXPECT_EQ(loses(*drop, "topic", id), m.value.to_double() != 1.0) << id;
    }
}

TEST(Selective, ARateBelowOneLosesThatShareOfTheSelectedMessages) {
    constexpr int kMessages = 200000;
    constexpr double kRate = 0.25;
    auto f = makeDrop(selective({{"kinds", {"control"}}, {"rate", kRate}}), 0.0, nullptr, 11);
    int lost = 0;
    for (int i = 0; i < kMessages; i++) lost += losesControl(*f, "SCADA", "B", i * 1e-3) ? 1 : 0;
    const double sigma = std::sqrt(kRate * (1 - kRate) / kMessages);
    EXPECT_NEAR(static_cast<double>(lost) / kMessages, kRate, 4 * sigma);
    EXPECT_EQ(f->state(0.0).at("selected"), kMessages);
    EXPECT_EQ(f->state(0.0).at("lost"), lost);
}

TEST(Selective, AMessageThatIsNotSelectedTakesNoDraw) {
    const json config = selective({{"kinds", {"control"}}, {"rate", 0.5}});
    auto only_controls = makeDrop(config, 0.0, nullptr, 12);
    auto mixed = makeDrop(config, 0.0, nullptr, 12);
    for (int i = 0; i < 2000; i++) {
        for (int m = 0; m < i % 4; m++) EXPECT_FALSE(loses(*mixed, "s", "U", tase2::SignalisationType::TM, i));
        ASSERT_EQ(losesControl(*mixed, "SCADA", "B", i), losesControl(*only_controls, "SCADA", "B", i)) << i;
    }
}

TEST(Selective, TheLossesOfAnotherFunctionOnTheElementDoNotMove) {
    // The element loses a share of everything (random) and, from a selective loss in a combination, the controls
    const json random = {{"type", "random"}, {"value", 0.1}};
    auto alone = makeDrop({{"type", "combined"}, {"functions", {random}}}, 0.0, nullptr, 5);
    auto with_selective = makeDrop({{"type", "combined"}, {"functions", {random, selective({{"kinds", {"control"}}, {"rate", 0.5}})}}}, 0.0, nullptr, 5);
    int lost = 0;
    for (int i = 0; i < 5000; i++) {
        const bool a = loses(*alone, "s", "U", tase2::SignalisationType::TM, i);
        ASSERT_EQ(loses(*with_selective, "s", "U", tase2::SignalisationType::TM, i), a) << i;  // a measurement: the same losses
        const bool c = losesControl(*alone, "SCADA", "B", i);
        const bool d = losesControl(*with_selective, "SCADA", "B", i);
        ASSERT_TRUE(!c || d) << i;  // a control lost by the random loss is lost with the selective one too
        lost += (d && !c) ? 1 : 0;
    }
    EXPECT_GT(lost, 2000);  // and the selective loss loses about half of the others
    EXPECT_LT(lost, 2500);
}

TEST(Selective, StateShowsTheSelectorsAndTheCounters) {
    const json config = selective({{"topics", {"substation_1", "PL*"}}, {"kinds", {"control"}}, {"rate", 0.5}, {"share", 0.9}, {"selection_seed", 3}});
    auto f = makeDrop(config);
    for (int i = 0; i < 100; i++) losesControl(*f, "substation_1", "B", i);
    for (int i = 0; i < 100; i++) loses(*f, "substation_1", "U", tase2::SignalisationType::TM, i);
    const json s = f->state(100.0);
    EXPECT_EQ(s.at("topics"), config.at("topics"));
    EXPECT_EQ(s.at("kinds"), config.at("kinds"));
    EXPECT_EQ(s.at("rate"), 0.5);
    EXPECT_EQ(s.at("share"), 0.9);
    EXPECT_EQ(s.at("selection_seed"), 3);
    EXPECT_FALSE(s.contains("type"));
    const uint64_t selected = s.at("selected"), lost = s.at("lost");
    EXPECT_TRUE(selected == 100 || selected == 0);  // substation_1 is in the share or not, for all its controls
    EXPECT_LE(lost, selected);
    auto all = makeDrop(selective({{"kinds", {"control"}}}));
    for (int i = 0; i < 10; i++) losesControl(*all, "x", "B", i);
    EXPECT_EQ(all->state(0.0).at("selected"), 10);
    EXPECT_EQ(all->state(0.0).at("lost"), 10);
}

TEST(Selective, DumpAndRestoreContinueIdenticallyWithTheCounters) {
    auto f = makeDrop(selective({{"topics", {"substation_*"}}, {"share", 0.5}, {"rate", 0.3}}), 0.0, nullptr, 13);
    const auto send = [](DropFunction& g, int i) { return loses(g, "substation_" + std::to_string(i % 37), "U", tase2::SignalisationType::TM, i); };
    for (int i = 0; i < 1000; i++) send(*f, i);
    auto restored = loadFromString<std::shared_ptr<DropFunction>>(saveToString(f));
    EXPECT_TRUE(restored->decidesFromMessage());
    EXPECT_EQ(restored->state(0.0), f->state(0.0));
    for (int i = 1000; i < 3000; i++) ASSERT_EQ(send(*restored, i), send(*f, i)) << i;
    EXPECT_EQ(restored->state(0.0), f->state(0.0));
    EXPECT_GT(f->state(0.0).at("lost").get<uint64_t>(), 0u);
}

TEST(Selective, WrongDescriptionsAreRefusedWithWhatToWrite) {
    EXPECT_TRUE(contains(refusal(selective(json::object())), "give at least one of 'topics', 'signals', 'kinds', 'share'"));
    EXPECT_TRUE(contains(refusal(selective({{"rate", 0.5}})), "'random'"));
    EXPECT_TRUE(contains(refusal(selective({{"kinds", {"control"}}, {"topic", {"a"}}})), "unknown parameter 'topic' (topics, signals, kinds, share, per, rate, selection_seed)"));
    EXPECT_TRUE(contains(refusal(selective({{"kinds", "control"}})), "'kinds' must be a list of analogue, status, control"));
    EXPECT_TRUE(contains(refusal(selective({{"kinds", json::array()}})), "'kinds' must not be empty"));
    EXPECT_TRUE(contains(refusal(selective({{"kinds", {"command"}}})), "unknown kind 'command' (analogue, status, control)"));
    EXPECT_TRUE(contains(refusal(selective({{"topics", "substation_1"}})), "'topics' must be a list of topics"));
    EXPECT_TRUE(contains(refusal(selective({{"topics", json::array()}})), "'topics' must not be empty"));
    EXPECT_TRUE(contains(refusal(selective({{"signals", {""}}})), "an entry of 'signals' is empty"));
    EXPECT_TRUE(contains(refusal(selective({{"signals", {1}}})), "'signals' must be a list of identifiers"));
    EXPECT_TRUE(contains(refusal(selective({{"share", 0}})), "'share' must be in ]0, 1]"));
    EXPECT_TRUE(contains(refusal(selective({{"share", 1.5}})), "'share' must be in ]0, 1]"));
    EXPECT_TRUE(contains(refusal(selective({{"share", "half"}})), "'share' must be in ]0, 1]"));
    EXPECT_TRUE(contains(refusal(selective({{"share", 0.5}, {"per", "source"}})), "'per' must be \"topic\""));
    EXPECT_TRUE(contains(refusal(selective({{"kinds", {"control"}}, {"per", "signal"}})), "give 'share' too"));
    EXPECT_TRUE(contains(refusal(selective({{"kinds", {"control"}}, {"rate", 0}})), "'rate' must be in ]0, 1]"));
    EXPECT_TRUE(contains(refusal(selective({{"kinds", {"control"}}, {"rate", 1.5}})), "'rate' must be in ]0, 1]"));
    EXPECT_TRUE(contains(refusal(selective({{"kinds", {"control"}}, {"rate", "all"}})), "'rate' must be in ]0, 1]"));
    EXPECT_TRUE(contains(refusal(selective({{"share", 0.5}, {"selection_seed", -1}})), "'selection_seed' must be a non-negative integer"));
    EXPECT_TRUE(contains(refusal(selective({{"share", 0.5}, {"selection_seed", 1.5}})), "'selection_seed' must be a non-negative integer"));
    EXPECT_EQ(refusal(selective({{"kinds", {"control"}}})), "");
    EXPECT_EQ(refusal(selective({{"share", 1}, {"per", "signal"}, {"rate", 1}})), "");
    EXPECT_TRUE(contains(refusal(selective({{"kinds", {"x"}}})), "Drop function 'selective': "));
}
